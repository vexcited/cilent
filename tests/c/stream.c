// response bodies streamed to a sink, through the libcurl client and through a client that buffers them.
#include <cilent/curl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define EXPECT(condition, what)                     \
  do {                                              \
    if (!(condition)) {                             \
      printf("FAIL line %d: %s\n", __LINE__, what); \
      return 1;                                     \
    }                                               \
  } while (0)

typedef struct collected {
  size_t len;
  size_t chunks;
  size_t stop_after;
  // the first chunk takes this long, the rest of a body coming meanwhile.
  long slow_ms;
  uint16_t status;
  bool sized;
  char first[8];
} collected;

static bool collect(void *userdata, const cilent_response *response, const uint8_t *data, size_t len) {
  collected *c = userdata;
  if (!c->chunks && c->slow_ms) nanosleep(&(struct timespec){0, c->slow_ms * 1000000}, nullptr);
  if (!c->chunks) memcpy(c->first, data, len < sizeof c->first - 1 ? len : sizeof c->first - 1);
  c->status = response->status;
  c->sized = cilent_response_header(response, "content-length") != nullptr;
  c->len += len;
  c->chunks++;
  return !c->stop_after || c->chunks < c->stop_after;
}

static cilent_error buffered_send(void *, const cilent_request *, cilent_response *response, char **) {
  *response = (cilent_response){.status = 200, .body = (uint8_t *)strdup("fake"), .body_len = 4};
  return CILENT_OK;
}

static cilent_error stream(const cilent_client *client, const char *url, uint64_t max, collected *c,
                           cilent_response *response, char **message) {
  cilent_request request = {.method = CILENT_METHOD_GET, .url = url, .timeout_ms = 5000, .max_response_len = max};
  return cilent_stream(client, &request, (cilent_sink){.userdata = c, .write = collect}, response, message);
}

int main(void) {
  const char *base = getenv("CILENT_TEST_URL");
  EXPECT(base, "CILENT_TEST_URL is set");
  char url[256];
  cilent_client curl = cilent_curl();
  cilent_response response = {};
  char *message = nullptr;

  collected c = {};
  snprintf(url, sizeof url, "%s/bytes/100000", base);
  EXPECT(stream(&curl, url, 0, &c, &response, &message) == CILENT_OK, "stream");
  EXPECT(c.len == 100000 && c.chunks > 1 && c.status == 200 && c.sized, "chunks with the status and headers");
  EXPECT(response.status == 200 && !response.body && !response.body_len, "the body is not buffered");
  EXPECT(cilent_response_header(&response, "content-length"), "the headers stay in the response");
  cilent_response_dispose(&response);

  c = (collected){.stop_after = 1};
  EXPECT(stream(&curl, url, 0, &c, &response, &message) == CILENT_ERROR_CANCELLED, "a sink stops the transfer");
  EXPECT(c.chunks == 1 && strstr(message, "sink"), "cancel message");
  free(message);
  message = nullptr;

  // the transfer ends while the sink holds its first chunk, the rest of the body waiting for it. this hung.
  c = (collected){.stop_after = 1, .slow_ms = 300};
  snprintf(url, sizeof url, "%s/late/40000", base);
  EXPECT(stream(&curl, url, 0, &c, &response, &message) == CILENT_ERROR_CANCELLED, "a slow sink stops a done transfer");
  EXPECT(c.chunks == 1, "nothing after the stop");
  free(message);
  message = nullptr;

  c = (collected){};
  snprintf(url, sizeof url, "%s/stream/100000", base);
  EXPECT(stream(&curl, url, 10000, &c, &response, &message) == CILENT_ERROR_TOO_LARGE, "streamed bodies are capped");
  EXPECT(c.len <= 10000 && strstr(message, "10000"), "the sink never sees more than the cap");
  free(message);
  message = nullptr;

  c = (collected){};
  snprintf(url, sizeof url, "%s/hello", base);
  EXPECT(cilent_send(&curl, &(cilent_request){.url = url}, &response, nullptr) == CILENT_OK, "plain send after");
  EXPECT(response.body_len == 5 && !memcmp(response.body, "hello", 5), "plain sends still buffer");
  cilent_response_dispose(&response);
  cilent_client_release(&curl);

  cilent_client buffered = {.send = buffered_send};
  c = (collected){};
  EXPECT(stream(&buffered, "fake", 0, &c, &response, &message) == CILENT_OK, "a buffering client");
  EXPECT(c.chunks == 1 && c.len == 4 && !strcmp(c.first, "fake") && !response.body, "one chunk");
  cilent_response_dispose(&response);

  c = (collected){.stop_after = 1};
  EXPECT(stream(&buffered, "fake", 0, &c, &response, &message) == CILENT_ERROR_CANCELLED, "its sink can stop");
  free(message);
  message = nullptr;

  c = (collected){};
  EXPECT(stream(&buffered, "fake", 3, &c, &response, &message) == CILENT_ERROR_TOO_LARGE, "its body is capped");
  EXPECT(!c.chunks && !response.body, "nothing reaches the sink");
  free(message);

  puts("c stream: all checks passed");
  return 0;
}
