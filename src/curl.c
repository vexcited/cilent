#include <cilent/curl.h>

#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

typedef struct client {
  // the handle of the requests sent apart from the shared multi, made when the first comes.
  CURL *curl;
  pthread_mutex_t lock;
  // the pins of the last request, removed from the dns cache of the handle before the next one.
  struct curl_slist *unpin;
} client;

typedef struct buffer {
  const cilent_request *request;
  const cilent_sink *sink;
  const cilent_source *source;
  cilent_response *response;
  size_t capacity;
  uint64_t received;
  uint64_t sent;
  bool too_large;
  bool stopped;
  bool source_failed;
  // a body began, the headers are what the sink reads from then on.
  bool body_started;
} buffer;

static pthread_once_t global_once = PTHREAD_ONCE_INIT;

// what every client knows of the hosts it talked to: their addresses and their tls sessions. a handle keeps both
// to itself otherwise, and the sixth client to ask a host resolves it and shakes hands in full like the first.
// connections stay each handle's own, curl shares none between threads.
static CURLSH *shared;
static pthread_mutex_t shared_locks[CURL_LOCK_DATA_LAST];

static void shared_lock(CURL *, curl_lock_data data, curl_lock_access, void *) {
  pthread_mutex_lock(&shared_locks[data]);
}

static void shared_unlock(CURL *, curl_lock_data data, void *) { pthread_mutex_unlock(&shared_locks[data]); }

static void global_init(void) {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  for (size_t i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_init(&shared_locks[i], nullptr);
  shared = curl_share_init();
  if (!shared) return;
  curl_share_setopt(shared, CURLSHOPT_LOCKFUNC, shared_lock);
  curl_share_setopt(shared, CURLSHOPT_UNLOCKFUNC, shared_unlock);
  curl_share_setopt(shared, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
  curl_share_setopt(shared, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
}

static size_t on_body(char *data, size_t size, size_t count, void *user) {
  buffer *b = user;
  cilent_response *res = b->response;
  size_t n = size * count;
  uint64_t max = b->request->max_response_len;
  b->received += n;
  if (max && b->received > max) {
    b->too_large = true;
    return 0;
  }
  if (b->sink) {
    b->stopped = !b->sink->write(b->sink->userdata, res, (const uint8_t *)data, n);
    return b->stopped ? 0 : n;
  }
  if (res->body_len + n > b->capacity) {
    size_t capacity = b->capacity ? b->capacity * 2 : 4096;
    while (capacity < res->body_len + n) capacity *= 2;
    uint8_t *grown = realloc(res->body, capacity);
    if (!grown) return 0;
    res->body = grown;
    b->capacity = capacity;
  }
  memcpy(res->body + res->body_len, data, n);
  res->body_len += n;
  return n;
}

// lets a sink stop a transfer that receives nothing, which never calls on_body.
static int on_progress(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  buffer *b = user;
  b->stopped = !b->sink->idle(b->sink->userdata);
  return b->stopped ? 1 : 0;
}

static size_t on_read(char *data, size_t size, size_t count, void *user) {
  buffer *b = user;
  size_t got = 0;
  if (!b->source->read(b->source->userdata, b->sent, (uint8_t *)data, size * count, &got)) {
    b->source_failed = true;
    return CURL_READFUNC_ABORT;
  }
  b->sent += got;
  return got;
}

static int on_seek(void *user, curl_off_t offset, int origin) {
  buffer *b = user;
  if (origin != SEEK_SET || offset < 0) return CURL_SEEKFUNC_CANTSEEK;
  b->sent = (uint64_t)offset;
  return CURL_SEEKFUNC_OK;
}

// whether the headers of the final response announce a body over the cap. a compressed length says nothing of
// the decoded size, the body is then checked as it arrives.
static bool announces_too_large(const buffer *b) {
  const cilent_response *res = b->response;
  uint64_t max = b->request->max_response_len;
  if (!max || b->request->method == CILENT_METHOD_HEAD || res->status < 200) return false;
  if (b->request->follow_redirects && res->status >= 300 && res->status < 400) return false;
  const char *length = cilent_response_header(res, "content-length");
  if (!length || cilent_response_header(res, "content-encoding")) return false;
  return strtoull(length, nullptr, 10) > max;
}

// keeps every header line of the last response, a redirect followed by curl starts the list over.
static size_t on_header(char *line, size_t size, size_t count, void *user) {
  buffer *b = user;
  cilent_response *res = b->response;
  size_t n = size * count;
  // trailers would change the headers under a sink reading them on another thread.
  if (b->body_started) return n;
  if (n > 5 && strncmp(line, "HTTP/", 5) == 0) {
    for (size_t i = 0; i < res->headers_count; i++) {
      free((void *)res->headers[i].name);
      free((void *)res->headers[i].value);
    }
    res->headers_count = 0;
    const char *code = memchr(line, ' ', n);
    res->status = code ? (uint16_t)strtoul(code + 1, nullptr, 10) : 0;
    return n;
  }
  if (n <= 2 && (line[0] == '\r' || line[0] == '\n')) {
    b->too_large = announces_too_large(b);
    return b->too_large ? 0 : n;
  }
  const char *colon = memchr(line, ':', n);
  if (!colon) return n;
  const char *value = colon + 1;
  const char *end = line + n;
  while (value < end && (*value == ' ' || *value == '\t')) value++;
  while (end > value && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ')) end--;
  cilent_header *grown = realloc(res->headers, (res->headers_count + 1) * sizeof *grown);
  if (!grown) return 0;
  res->headers = grown;
  res->headers[res->headers_count++] = (cilent_header){
    .name = strndup(line, (size_t)(colon - line)),
    .value = strndup(value, (size_t)(end - value)),
  };
  return n;
}

static const char *method_name(cilent_method method) {
  switch (method) {
    case CILENT_METHOD_HEAD: return "HEAD";
    case CILENT_METHOD_POST: return "POST";
    case CILENT_METHOD_PUT: return "PUT";
    case CILENT_METHOD_PATCH: return "PATCH";
    case CILENT_METHOD_DELETE: return "DELETE";
    default: return "GET";
  }
}

static cilent_error error_code(CURLcode rc) {
  switch (rc) {
    case CURLE_OPERATION_TIMEDOUT: return CILENT_ERROR_TIMEOUT;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_CERTPROBLEM: return CILENT_ERROR_TLS;
    case CURLE_ABORTED_BY_CALLBACK: return CILENT_ERROR_CANCELLED;
    case CURLE_URL_MALFORMAT:
    case CURLE_UNSUPPORTED_PROTOCOL: return CILENT_ERROR_INVALID_REQUEST;
    default: return CILENT_ERROR_NETWORK;
  }
}

static const char *protocol_names(uint8_t protocols) {
  switch (protocols & (CILENT_PROTOCOL_HTTP | CILENT_PROTOCOL_HTTPS)) {
    case CILENT_PROTOCOL_HTTP: return "http";
    case CILENT_PROTOCOL_HTTPS: return "https";
    default: return "http,https";
  }
}

// the port of `url`, its scheme's when it names none.
static long url_port(const char *url) {
  CURLU *u = curl_url();
  char *port = nullptr;
  long n = 0;
  if (u && !curl_url_set(u, CURLUPART_URL, url, 0) && !curl_url_get(u, CURLUPART_PORT, &port, CURLU_DEFAULT_PORT))
    n = strtol(port, nullptr, 10);
  curl_free(port);
  curl_url_cleanup(u);
  return n;
}

static long pin_port(const cilent_pin *pin, long url_port) { return pin->port ? pin->port : url_port; }

// the pins as curl resolve entries, `host:port:address,address`, after the removal of the previous ones, which
// curl would keep in the dns cache of the handle. false when a pin can't be read.
static bool resolve_entries(client *self, const cilent_request *request, struct curl_slist **out) {
  struct curl_slist *list = nullptr, *unpin = nullptr;
  for (struct curl_slist *e = self->unpin; e; e = e->next) list = curl_slist_append(list, e->data);
  long port = request->pins_count ? url_port(request->url) : 0;
  bool ok = !request->pins_count || port;
  for (size_t i = 0; i < request->pins_count && ok; i++) {
    const cilent_pin *pin = &request->pins[i];
    ok = pin->host && *pin->host && !strchr(pin->host, ':') && pin->address && *pin->address;
  }
  for (size_t i = 0; i < request->pins_count && ok; i++) {
    const cilent_pin *pin = &request->pins[i];
    bool seen = false;
    for (size_t j = 0; j < i && !seen; j++)
      seen = pin_port(&request->pins[j], port) == pin_port(pin, port) && !strcasecmp(request->pins[j].host, pin->host);
    if (seen) continue;
    size_t len = (size_t)snprintf(nullptr, 0, "%s:%ld:", pin->host, pin_port(pin, port));
    for (size_t j = i; j < request->pins_count; j++) {
      const cilent_pin *same = &request->pins[j];
      if (pin_port(same, port) == pin_port(pin, port) && !strcasecmp(same->host, pin->host))
        len += strlen(same->address) + 3;
    }
    char *line = malloc(len + 1);
    if (!line) {
      ok = false;
      break;
    }
    size_t at = (size_t)snprintf(line, len + 1, "%s:%ld:", pin->host, pin_port(pin, port));
    const char *sep = "";
    for (size_t j = i; j < request->pins_count; j++) {
      const cilent_pin *same = &request->pins[j];
      if (pin_port(same, port) != pin_port(pin, port) || strcasecmp(same->host, pin->host)) continue;
      // curl reads v6 addresses in brackets.
      at += (size_t)snprintf(line + at, len + 1 - at, strchr(same->address, ':') ? "%s[%s]" : "%s%s", sep,
                             same->address);
      sep = ",";
    }
    list = curl_slist_append(list, line);
    free(line);
    char removal[320];
    snprintf(removal, sizeof removal, "-%s:%ld", pin->host, pin_port(pin, port));
    unpin = curl_slist_append(unpin, removal);
  }
  if (!ok) {
    curl_slist_free_all(list);
    curl_slist_free_all(unpin);
    return false;
  }
  curl_slist_free_all(self->unpin);
  self->unpin = unpin;
  *out = list;
  return true;
}

static struct curl_slist *header_lines(const cilent_request *request) {
  struct curl_slist *headers = nullptr;
  for (size_t i = 0; i < request->headers_count; i++) {
    // a line of its own length, a token in a header may take kilobytes.
    const cilent_header *h = &request->headers[i];
    size_t len = strlen(h->name) + strlen(h->value) + 3;
    char *line = malloc(len);
    if (!line) continue;
    snprintf(line, len, "%s: %s", h->name, h->value);
    headers = curl_slist_append(headers, line);
    free(line);
  }
  return headers;
}

// the options every request takes, wherever it is sent from.
static void configure(CURL *curl, const cilent_request *request, buffer *b, struct curl_slist *headers,
                      char *error) {
  curl_easy_setopt(curl, CURLOPT_URL, request->url);
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method_name(request->method));
  if (request->method == CILENT_METHOD_HEAD) curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
  if (!b->source && (request->body_len || request->method == CILENT_METHOD_POST)) {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request->body ? (const char *)request->body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)request->body_len);
  }
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, request->follow_redirects ? 1L : 0L);
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, protocol_names(request->protocols));
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, protocol_names(request->protocols));
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  if (request->timeout_ms) curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)request->timeout_ms);
  if (request->connect_timeout_ms)
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)request->connect_timeout_ms);
  // an empty proxy overrides the proxy variables of the environment.
  if (request->no_proxy) curl_easy_setopt(curl, CURLOPT_PROXY, "");
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, b);
}

// what a transfer failed of, with its message.
static cilent_error failure(const buffer *b, CURLcode rc, const char *error, char **message) {
  if (b->too_large) {
    *message = malloc(64);
    if (*message)
      snprintf(*message, 64, "the response body exceeds %llu bytes", (unsigned long long)b->request->max_response_len);
    return CILENT_ERROR_TOO_LARGE;
  }
  if (b->stopped) {
    *message = strdup("the sink stopped the transfer");
    return CILENT_ERROR_CANCELLED;
  }
  if (b->source_failed) {
    *message = strdup("the source stopped the transfer");
    return CILENT_ERROR_CANCELLED;
  }
  *message = strdup(*error ? error : curl_easy_strerror(rc));
  return error_code(rc);
}

// every request without pins nor an upload runs on one multi handle, driven by a thread of its own, so the clients
// share their connections, their http/2 streams and the certificates curl read, close to a megabyte a handle held
// apart. the caller's thread still blocks in `send`, and calls the sink.

// body bytes waiting for the caller's thread past this pause the transfer until it took them.
constexpr size_t PENDING_MAX = 64 << 10;

typedef struct transfer {
  buffer b;
  CURL *curl;
  pthread_cond_t changed;
  // what the engine took for the sink, handed to it by the caller's thread.
  uint8_t *pending;
  size_t pending_len, pending_cap;
  // curl holds the bytes it could not hand over, and gives them again once resumed.
  bool paused;
  // asked of the engine, and whether it still has to read them.
  bool add, resume, cancel, queued;
  struct transfer *next;
  // the engine's own.
  bool added;
  bool done;
  CURLcode result;
  char error[CURL_ERROR_SIZE];
  // the final status and url, given to the response once the sink is done
  // with it.
  long status;
  char *url;
} transfer;

static struct {
  pthread_mutex_t lock;
  CURLM *multi;
  transfer *queue;
} engine = {.lock = PTHREAD_MUTEX_INITIALIZER};

static pthread_once_t engine_once = PTHREAD_ONCE_INIT;

// under the engine's lock.
static void post(transfer *t) {
  if (!t->queued) {
    t->queued = true;
    t->next = engine.queue;
    engine.queue = t;
  }
  curl_multi_wakeup(engine.multi);
}

static size_t on_shared_body(char *data, size_t size, size_t count, void *user) {
  transfer *t = user;
  buffer *b = &t->b;
  size_t n = size * count;
  if (!b->sink) return on_body(data, size, count, b);

  uint64_t max = b->request->max_response_len;
  if (max && b->received + n > max) {
    b->too_large = true;
    return 0;
  }
  pthread_mutex_lock(&engine.lock);
  if (b->stopped || t->cancel) {
    pthread_mutex_unlock(&engine.lock);
    return 0;
  }
  if (t->pending_len && t->pending_len + n > PENDING_MAX) {
    t->paused = true;
    pthread_mutex_unlock(&engine.lock);
    return CURL_WRITEFUNC_PAUSE;
  }
  if (t->pending_len + n > t->pending_cap) {
    size_t cap = t->pending_cap ? t->pending_cap : 16384;
    while (cap < t->pending_len + n) cap *= 2;
    uint8_t *grown = realloc(t->pending, cap);
    if (!grown) {
      pthread_mutex_unlock(&engine.lock);
      return 0;
    }
    t->pending = grown;
    t->pending_cap = cap;
  }
  memcpy(t->pending + t->pending_len, data, n);
  t->pending_len += n;
  b->received += n;
  b->body_started = true;
  pthread_cond_broadcast(&t->changed);
  pthread_mutex_unlock(&engine.lock);
  return n;
}

// on the engine's thread, after which it never touches `t` again.
static void finish(transfer *t, CURLcode rc) {
  if (t->added) curl_multi_remove_handle(engine.multi, t->curl);
  long status = 0;
  char *effective = nullptr;
  curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &status);
  curl_easy_getinfo(t->curl, CURLINFO_EFFECTIVE_URL, &effective);
  pthread_mutex_lock(&engine.lock);
  t->result = rc;
  if (rc == CURLE_OK) {
    t->status = status;
    t->url = effective ? strdup(effective) : nullptr;
  }
  t->done = true;
  pthread_cond_broadcast(&t->changed);
  pthread_mutex_unlock(&engine.lock);
}

static void *engine_run(void *) {
  for (;;) {
    pthread_mutex_lock(&engine.lock);
    transfer *queue = engine.queue;
    engine.queue = nullptr;
    pthread_mutex_unlock(&engine.lock);

    while (queue) {
      pthread_mutex_lock(&engine.lock);
      transfer *t = queue;
      queue = t->next;
      bool add = t->add, resume = t->resume, cancel = t->cancel, done = t->done;
      t->add = t->resume = false;
      t->queued = false;
      // a finished transfer may be gone as soon as it leaves the queue.
      if (done) pthread_cond_broadcast(&t->changed);
      pthread_mutex_unlock(&engine.lock);
      if (done) continue;

      if (add && !cancel) {
        t->added = curl_multi_add_handle(engine.multi, t->curl) == CURLM_OK;
        if (!t->added) {
          finish(t, CURLE_FAILED_INIT);
          continue;
        }
      }
      if (cancel) {
        finish(t, CURLE_ABORTED_BY_CALLBACK);
        continue;
      }
      if (resume) curl_easy_pause(t->curl, CURLPAUSE_CONT);
    }

    int running = 0;
    curl_multi_perform(engine.multi, &running);
    int left = 0;
    for (CURLMsg *m; (m = curl_multi_info_read(engine.multi, &left));) {
      if (m->msg != CURLMSG_DONE) continue;
      transfer *t = nullptr;
      curl_easy_getinfo(m->easy_handle, CURLINFO_PRIVATE, (char **)&t);
      CURLcode rc = m->data.result;
      if (t) finish(t, rc);
    }
    curl_multi_poll(engine.multi, nullptr, 0, 1000, nullptr);
  }
  return nullptr;
}

static void engine_start(void) {
  CURLM *multi = curl_multi_init();
  if (!multi) return;
  pthread_t thread;
  engine.multi = multi;
  if (pthread_create(&thread, nullptr, engine_run, nullptr)) {
    curl_multi_cleanup(multi);
    engine.multi = nullptr;
    return;
  }
  pthread_detach(thread);
}

// hands the pending bytes to the sink until the transfer is done, under the engine's lock.
static void serve(transfer *t) {
  const cilent_sink *sink = t->b.sink;
  while (!t->done || t->queued || t->pending_len) {
    if (t->pending_len && !t->b.stopped) {
      uint8_t *chunk = t->pending;
      size_t len = t->pending_len;
      t->pending = nullptr;
      t->pending_len = t->pending_cap = 0;
      if (t->paused && !t->done) {
        t->paused = false;
        t->resume = true;
        post(t);
      }
      pthread_mutex_unlock(&engine.lock);
      bool going = sink->write(sink->userdata, t->b.response, chunk, len);
      free(chunk);
      pthread_mutex_lock(&engine.lock);
      // a sink stopping the last bytes stops the transfer too, as on a handle of the client's own.
      if (!going) t->b.stopped = true;
      if (!going && !t->done) {
        t->cancel = true;
        post(t);
      }
      continue;
    }
    // bytes a stopped sink never takes. a transfer done meanwhile has nothing
    // left to wake this.
    if (t->pending_len) {
      free(t->pending);
      t->pending = nullptr;
      t->pending_len = t->pending_cap = 0;
      continue;
    }
    if (t->done) {
      pthread_cond_wait(&t->changed, &engine.lock);
      continue;
    }

    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 1;
    // a transfer receiving nothing asks the sink whether it is still wanted.
    if (pthread_cond_timedwait(&t->changed, &engine.lock, &until) && !t->done && !t->b.stopped && sink->idle) {
      pthread_mutex_unlock(&engine.lock);
      bool going = sink->idle(sink->userdata);
      pthread_mutex_lock(&engine.lock);
      if (!going && !t->done) {
        t->b.stopped = t->cancel = true;
        post(t);
      }
    }
  }
}

static cilent_error send_shared(const cilent_request *request, cilent_response *response, char **message) {
  transfer t = {.b = {.request = request, .sink = cilent_request_sink(request), .response = response}};
  t.curl = curl_easy_init();
  if (!t.curl) {
    *message = strdup("curl could not make a handle");
    return CILENT_ERROR_NETWORK;
  }
  struct curl_slist *headers = header_lines(request);
  configure(t.curl, request, &t.b, headers, t.error);
  curl_easy_setopt(t.curl, CURLOPT_WRITEFUNCTION, on_shared_body);
  curl_easy_setopt(t.curl, CURLOPT_WRITEDATA, &t);
  curl_easy_setopt(t.curl, CURLOPT_PRIVATE, &t);
  if (shared) curl_easy_setopt(t.curl, CURLOPT_SHARE, shared);
  pthread_cond_init(&t.changed, nullptr);

  pthread_mutex_lock(&engine.lock);
  t.add = true;
  post(&t);
  if (t.b.sink) {
    serve(&t);
  } else {
    while (!t.done || t.queued) pthread_cond_wait(&t.changed, &engine.lock);
  }
  pthread_mutex_unlock(&engine.lock);

  curl_easy_cleanup(t.curl);
  curl_slist_free_all(headers);
  pthread_cond_destroy(&t.changed);
  free(t.pending);
  if (t.result == CURLE_OK) {
    response->status = (uint16_t)t.status;
    response->url = t.url;
  }
  if (t.result == CURLE_OK && !t.b.stopped) return CILENT_OK;
  cilent_response_dispose(response);
  return failure(&t.b, t.result, t.error, message);
}

static cilent_error client_send(void *userdata, const cilent_request *request, cilent_response *response,
                                char **message) {
  client *self = userdata;
  *response = (cilent_response){};
  pthread_once(&engine_once, engine_start);
  // pins stay in the dns cache of the handle that used them, and an upload reads its source on the thread that
  // sends it: both keep the client's own handle.
  if (!request->pins_count && !cilent_request_source(request) && engine.multi)
    return send_shared(request, response, message);

  buffer b = {.request = request,
              .sink = cilent_request_sink(request),
              .source = cilent_request_source(request),
              .response = response};
  struct curl_slist *headers = header_lines(request);
  char error[CURL_ERROR_SIZE] = {};

  pthread_mutex_lock(&self->lock);
  struct curl_slist *resolve = nullptr;
  if ((request->pins_count || self->unpin) && !resolve_entries(self, request, &resolve)) {
    pthread_mutex_unlock(&self->lock);
    curl_slist_free_all(headers);
    *message = strdup("a pin names no host, no address or no port");
    return CILENT_ERROR_INVALID_REQUEST;
  }
  if (!self->curl) self->curl = curl_easy_init();
  CURL *curl = self->curl;
  // the handle is reused so connections stay alive between requests, only the options are reset.
  curl_easy_reset(curl);
  configure(curl, request, &b, headers, error);
  // pinned addresses are this request's alone, they stay out of what the clients share.
  if (shared && !request->pins_count && !self->unpin) curl_easy_setopt(curl, CURLOPT_SHARE, shared);
  if (b.source) {
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, on_read);
    curl_easy_setopt(curl, CURLOPT_READDATA, &b);
    curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, on_seek);
    curl_easy_setopt(curl, CURLOPT_SEEKDATA, &b);
    curl_off_t len = b.source->len == CILENT_LENGTH_UNKNOWN ? -1 : (curl_off_t)b.source->len;
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, len);
  }
  if (resolve) curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve);
  if (request->pins_count) {
    // connections are matched by host name, one opened before the pins could lead elsewhere.
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 1L);
  }
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &b);
  if (b.sink && b.sink->idle) {
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &b);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  }
  CURLcode rc = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  char *effective = nullptr;
  curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
  if (rc == CURLE_OK && effective) response->url = strdup(effective);
  pthread_mutex_unlock(&self->lock);
  curl_slist_free_all(headers);
  curl_slist_free_all(resolve);

  if (rc != CURLE_OK) {
    cilent_response_dispose(response);
    return failure(&b, rc, error, message);
  }
  response->status = (uint16_t)status;
  return CILENT_OK;
}

static void client_release(void *userdata) {
  client *self = userdata;
  curl_easy_cleanup(self->curl);
  curl_slist_free_all(self->unpin);
  pthread_mutex_destroy(&self->lock);
  free(self);
}

cilent_client cilent_curl(void) {
  pthread_once(&global_once, global_init);
  client *self = calloc(1, sizeof *self);
  pthread_mutex_init(&self->lock, nullptr);
  return (cilent_client){.userdata = self, .send = client_send, .release = client_release};
}
