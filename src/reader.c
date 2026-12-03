#include <cilent/reader.h>

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// bytes a lane holds past its reads, and keeps behind the last one for a read that steps back.
constexpr size_t HELD = 1 << 20;
constexpr uint64_t BEHIND = 64 << 10;
// a read this far past what a lane brought waits for it to get there rather than sending another.
constexpr uint64_t AHEAD = 512 << 10;
// transfers in a row that may end with nothing before a read gives up.
constexpr uint32_t TRIES = 3;
// the start of the file, kept apart from the lanes: players read its headers again and again.
constexpr size_t HEAD = 256 << 10;
// places of the file read at once: a player reading the start, the index at the end and where it plays, each keeps
// its own transfer and bytes instead of taking another's.
constexpr size_t LANES = 3;

typedef struct lane {
  struct cilent_reader *reader;
  cilent_client client;
  // the bytes of the file from `start` its transfers brought, `held` of them.
  uint8_t *bytes;
  uint64_t start;
  size_t held;
  // bumped for every transfer asked for, which tells a running one it is no longer wanted.
  uint64_t serial;
  // a transfer from `want` waits for the lane's thread.
  bool asked;
  uint64_t want;
  // the transfer of `serial` saw its headers, and ended.
  bool answered, ended;
  cilent_error ended_with;
  // bytes of the response before `start`, from a server ignoring the range.
  uint64_t skip;
  uint32_t broken;
  // the end of the last read, the bytes before it less BEHIND may go.
  uint64_t read_at;
  // when a read last used it, the lane used longest ago is the one sent elsewhere.
  uint64_t used;
  // reads waiting for its bytes, which no other read may send elsewhere.
  uint32_t waiting;
} lane;

struct cilent_reader {
  cilent_client (*make)(void);
  char *url;
  cilent_header *headers;
  size_t headers_count;
  bool follow_redirects, no_proxy;
  uint8_t protocols;
  uint32_t connect_timeout_ms;

  pthread_mutex_t lock;
  pthread_cond_t changed;

  // what the first response told.
  bool opened;
  cilent_error failed;
  uint64_t len;
  char *type;

  uint8_t *head;
  size_t head_held;
  lane lanes[LANES];
  size_t lanes_count;
  // lane threads still running, the last to end frees the reader once it was freed.
  size_t threads;
  uint64_t clock;
  bool stopped, freed;
};

typedef struct {
  lane *lane;
  uint64_t serial;
} transfer;

static bool wanted(const lane *l, uint64_t serial) {
  return !l->reader->stopped && !l->reader->freed && serial == l->serial;
}

static void ask(lane *l, uint64_t offset) {
  l->want = offset;
  l->asked = true;
  l->serial++;
  l->used = ++l->reader->clock;
  pthread_cond_broadcast(&l->reader->changed);
}

// takes the headers of the lane's transfer, false when what follows is not the file from `start`.
static bool answer(lane *l, const cilent_response *res) {
  cilent_reader *r = l->reader;
  l->answered = true;
  uint64_t len = UINT64_MAX;
  bool ok = true;

  if (res->status == 206) {
    const char *range = cilent_response_header(res, "content-range");
    const char *total = range ? strrchr(range, '/') : nullptr;
    ok = total && strncasecmp(range, "bytes ", 6) == 0 && strtoull(range + 6, nullptr, 10) == l->start;
    if (ok && total[1] != '*') len = strtoull(total + 1, nullptr, 10);
  } else if (res->status == 200) {
    const char *length = cilent_response_header(res, "content-length");
    if (length && !cilent_response_header(res, "content-encoding")) len = strtoull(length, nullptr, 10);
    l->skip = l->start;
  } else {
    ok = false;
  }

  if (!r->opened) {
    r->opened = true;
    r->len = len;
    const char *type = cilent_response_header(res, "content-type");
    r->type = type ? strdup(type) : nullptr;
    r->failed = ok && len != UINT64_MAX ? CILENT_OK : CILENT_ERROR_INVALID_REQUEST;
  }

  pthread_cond_broadcast(&r->changed);
  return ok && !r->failed;
}

static bool take(void *user, const cilent_response *res, const uint8_t *data, size_t n) {
  transfer *t = user;
  lane *l = t->lane;
  cilent_reader *r = l->reader;
  pthread_mutex_lock(&r->lock);
  bool going = wanted(l, t->serial);
  if (going && n && !l->answered) going = answer(l, res);
  if (going && n) l->broken = 0;

  while (going && n) {
    if (l->skip) {
      size_t k = l->skip < n ? (size_t)l->skip : n;
      l->skip -= k;
      data += k;
      n -= k;
      continue;
    }

    if (l->held == HELD) {
      // only what makes room goes, players read the start of a file again and again.
      uint64_t keep = l->read_at > BEHIND ? l->read_at - BEHIND : 0;
      uint64_t gone = keep > l->start ? keep - l->start : 0;
      uint64_t room = n > HELD / 16 ? n : HELD / 16;
      gone = gone < room ? gone : room;
      gone = gone < l->held ? gone : l->held;

      if (gone) {
        memmove(l->bytes, l->bytes + gone, l->held - (size_t)gone);
        l->held -= (size_t)gone;
        l->start += gone;
      } else {
        pthread_cond_wait(&r->changed, &r->lock);
        going = wanted(l, t->serial);
      }
      continue;
    }

    size_t k = HELD - l->held < n ? HELD - l->held : n;
    uint64_t at = l->start + l->held;
    if (at == r->head_held && at < HEAD) {
      size_t h = HEAD - at < k ? HEAD - (size_t)at : k;
      memcpy(r->head + at, data, h);
      r->head_held += h;
    }
    memcpy(l->bytes + l->held, data, k);
    l->held += k;
    data += k;
    n -= k;
    pthread_cond_broadcast(&r->changed);
  }

  pthread_mutex_unlock(&r->lock);
  return going;
}

static bool idle(void *user) {
  transfer *t = user;
  pthread_mutex_lock(&t->lane->reader->lock);
  bool going = wanted(t->lane, t->serial);
  pthread_mutex_unlock(&t->lane->reader->lock);
  return going;
}

static void destroy(cilent_reader *r) {
  for (size_t i = 0; i < r->lanes_count; i++) {
    cilent_client_release(&r->lanes[i].client);
    free(r->lanes[i].bytes);
  }
  for (size_t i = 0; i < r->headers_count; i++) {
    free((void *)r->headers[i].name);
    free((void *)r->headers[i].value);
  }
  free(r->headers);
  free(r->head);
  free(r->url);
  free(r->type);
  pthread_cond_destroy(&r->changed);
  pthread_mutex_destroy(&r->lock);
  free(r);
}

static void send_from(lane *l, uint64_t serial, uint64_t from) {
  cilent_reader *r = l->reader;
  char range[48];
  snprintf(range, sizeof range, "bytes=%" PRIu64 "-", from);
  cilent_header *headers = malloc((r->headers_count + 2) * sizeof *headers);
  if (!headers) return;
  if (r->headers_count) memcpy(headers, r->headers, r->headers_count * sizeof *headers);
  headers[r->headers_count] = (cilent_header){"Range", range};
  // offsets are the file's own, never those of a compressed body.
  headers[r->headers_count + 1] = (cilent_header){"Accept-Encoding", "identity"};

  cilent_request request = {
    .method = CILENT_METHOD_GET,
    .url = r->url,
    .headers = headers,
    .headers_count = r->headers_count + 2,
    .follow_redirects = r->follow_redirects,
    .no_proxy = r->no_proxy,
    .protocols = r->protocols,
    .connect_timeout_ms = r->connect_timeout_ms,
  };
  transfer t = {l, serial};
  cilent_response response = {};
  char *message = nullptr;
  cilent_error e = cilent_stream(&l->client, &request, (cilent_sink){.userdata = &t, .write = take, .idle = idle},
                                 &response, &message);
  free(message);
  free(headers);

  pthread_mutex_lock(&r->lock);
  if (serial == l->serial) {
    // a response with no body never reached the sink.
    if (e == CILENT_OK && !l->answered) answer(l, &response);
    if (!r->opened) {
      r->opened = true;
      r->failed = e ? e : CILENT_ERROR_NETWORK;
    }
    l->ended = true;
    l->ended_with = e;
    pthread_cond_broadcast(&r->changed);
  }
  pthread_mutex_unlock(&r->lock);
  cilent_response_dispose(&response);
}

static void *run(void *user) {
  lane *l = user;
  cilent_reader *r = l->reader;
  pthread_mutex_lock(&r->lock);

  while (!r->freed) {
    if (!l->asked || r->stopped) {
      pthread_cond_wait(&r->changed, &r->lock);
      continue;
    }

    l->asked = false;
    l->start = l->read_at = l->want;
    l->held = 0;
    l->skip = 0;
    l->answered = l->ended = false;
    l->ended_with = CILENT_OK;
    uint64_t serial = l->serial, from = l->want;
    pthread_mutex_unlock(&r->lock);
    send_from(l, serial, from);
    pthread_mutex_lock(&r->lock);
  }

  bool last = --r->threads == 0;
  pthread_mutex_unlock(&r->lock);
  if (last) destroy(r);
  return nullptr;
}

// a lane of its own for a place of the file, null when there is no room for one or it could not start.
static lane *add_lane(cilent_reader *r) {
  if (r->lanes_count == LANES) return nullptr;
  lane *l = &r->lanes[r->lanes_count];
  *l = (lane){.reader = r, .bytes = malloc(HELD)};
  if (!l->bytes) return nullptr;
  l->client = r->make();

  pthread_t thread;
  if (pthread_create(&thread, nullptr, run, l)) {
    cilent_client_release(&l->client);
    free(l->bytes);
    return nullptr;
  }

  pthread_detach(thread);
  r->lanes_count++;
  r->threads++;
  return l;
}

static char *copy(const char *s) { return s ? strdup(s) : nullptr; }

cilent_reader *cilent_reader_new(cilent_client (*make)(void), const cilent_request *request) {
  cilent_reader *r = calloc(1, sizeof *r);
  if (!r) return nullptr;

  r->make = make;
  r->url = copy(request->url);
  r->headers = request->headers_count ? calloc(request->headers_count, sizeof *r->headers) : nullptr;
  for (size_t i = 0; r->headers && i < request->headers_count; i++) {
    r->headers[r->headers_count++] =
      (cilent_header){copy(request->headers[i].name), copy(request->headers[i].value)};
  }
  r->follow_redirects = request->follow_redirects;
  r->no_proxy = request->no_proxy;
  r->protocols = request->protocols;
  r->connect_timeout_ms = request->connect_timeout_ms;
  r->head = malloc(HEAD);
  pthread_mutex_init(&r->lock, nullptr);
  pthread_cond_init(&r->changed, nullptr);

  pthread_mutex_lock(&r->lock);
  lane *first = r->url && r->head && (r->headers || !request->headers_count) ? add_lane(r) : nullptr;
  if (first) ask(first, 0);
  pthread_mutex_unlock(&r->lock);

  if (!first) {
    destroy(r);
    return nullptr;
  }

  return r;
}

cilent_error cilent_reader_open(cilent_reader *r, uint64_t *len, const char **type) {
  pthread_mutex_lock(&r->lock);
  while (!r->opened && !r->stopped) pthread_cond_wait(&r->changed, &r->lock);
  cilent_error e = r->stopped ? CILENT_ERROR_CANCELLED : r->failed;
  if (!e) {
    *len = r->len;
    *type = r->type;
  }
  pthread_mutex_unlock(&r->lock);
  return e;
}

// whether the lane is on its way to `offset`, or will be once its thread takes what was asked.
static bool coming(const lane *l, uint64_t offset) {
  if (l->asked) return offset >= l->want && offset - l->want <= AHEAD;
  return !l->ended && offset >= l->start + l->held && offset - l->start - l->held <= AHEAD;
}

static bool done(const cilent_reader *r, const lane *l) {
  return !l->asked && (l->ended || (r->opened && l->start + l->held >= r->len));
}

// the lane to send to `offset`: the one that ended right before it, else a new one, else one that ended, else the
// one used longest ago. null with no error while every lane has reads waiting on it.
static lane *lane_for(cilent_reader *r, uint64_t offset, cilent_error *e) {
  for (size_t i = 0; i < r->lanes_count; i++) {
    lane *l = &r->lanes[i];
    if (!l->asked && l->ended && offset >= l->start && offset - l->start - l->held <= AHEAD) {
      // transfers that end without bringing a byte, a server cutting every one short.
      if (++l->broken >= TRIES) {
        *e = l->ended_with ? l->ended_with : CILENT_ERROR_NETWORK;
        return nullptr;
      }
      return l;
    }
  }

  lane *l = add_lane(r);
  if (l) return l;

  // a lane done bringing bytes, as a peek at the end of the file is, goes before one still bringing them.
  for (size_t i = 0; i < r->lanes_count; i++) {
    lane *c = &r->lanes[i];
    if (c->waiting) continue;
    if (!l || (done(r, c) && !done(r, l)) || (done(r, c) == done(r, l) && c->used < l->used)) l = c;
  }
  return l;
}

cilent_error cilent_reader_read(cilent_reader *r, uint64_t offset, uint8_t *data, size_t cap, size_t *got) {
  *got = 0;
  cilent_error e = CILENT_OK;
  pthread_mutex_lock(&r->lock);

  while (cap) {
    if (r->stopped) {
      e = CILENT_ERROR_CANCELLED;
      break;
    }

    if (r->opened && r->failed) {
      e = r->failed;
      break;
    }

    if (r->opened && offset >= r->len) break;

    if (offset < r->head_held) {
      size_t k = r->head_held - (size_t)offset < cap ? r->head_held - (size_t)offset : cap;
      memcpy(data, r->head + offset, k);
      *got = k;
      break;
    }

    lane *there = nullptr, *on_way = nullptr;
    for (size_t i = 0; i < r->lanes_count && !there; i++) {
      lane *l = &r->lanes[i];
      if (!l->asked && offset >= l->start && offset < l->start + l->held) there = l;
      else if (!on_way && coming(l, offset)) on_way = l;
    }

    if (there) {
      uint64_t left = there->start + there->held - offset;
      size_t k = left < cap ? (size_t)left : cap;
      memcpy(data, there->bytes + (offset - there->start), k);
      *got = k;
      there->read_at = offset + k;
      there->used = ++r->clock;
      pthread_cond_broadcast(&r->changed);
      break;
    }

    if (!on_way) {
      on_way = lane_for(r, offset, &e);
      if (e) break;
      if (!on_way) {
        pthread_cond_wait(&r->changed, &r->lock);
        continue;
      }
      ask(on_way, offset);
    }

    if (offset > on_way->read_at) on_way->read_at = offset;
    on_way->used = ++r->clock;
    on_way->waiting++;
    pthread_cond_broadcast(&r->changed);
    pthread_cond_wait(&r->changed, &r->lock);
    on_way->waiting--;
    // a read that waited for another may send this lane elsewhere now.
    pthread_cond_broadcast(&r->changed);
  }

  pthread_mutex_unlock(&r->lock);
  return e;
}

uint64_t cilent_reader_held(cilent_reader *r, uint64_t offset) {
  pthread_mutex_lock(&r->lock);
  uint64_t end = offset < r->head_held ? r->head_held : offset;
  for (bool grew = true; grew;) {
    grew = false;
    for (size_t i = 0; i < r->lanes_count; i++) {
      const lane *l = &r->lanes[i];
      if (!l->asked && end >= l->start && end < l->start + l->held) {
        end = l->start + l->held;
        grew = true;
      }
    }
  }
  pthread_mutex_unlock(&r->lock);
  return end;
}

void cilent_reader_stop(cilent_reader *r) {
  pthread_mutex_lock(&r->lock);
  r->stopped = true;
  pthread_cond_broadcast(&r->changed);
  pthread_mutex_unlock(&r->lock);
}

void cilent_reader_free(cilent_reader *r) {
  if (!r) return;
  pthread_mutex_lock(&r->lock);
  r->stopped = r->freed = true;
  pthread_cond_broadcast(&r->changed);
  pthread_mutex_unlock(&r->lock);
}
