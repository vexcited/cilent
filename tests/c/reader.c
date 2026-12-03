#include <cilent/curl.h>
#include <cilent/reader.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPECT(condition, what)                     \
  do {                                              \
    if (!(condition)) {                             \
      printf("FAIL line %d: %s\n", __LINE__, what); \
      return 1;                                     \
    }                                               \
  } while (0)

static char url[256];

static cilent_reader *reader_of(const char *path) {
  snprintf(url, sizeof url, "%s%s", getenv("CILENT_TEST_URL"), path);
  return cilent_reader_new(cilent_curl, &(cilent_request){.url = url});
}

// reads `len` bytes at `offset` whole, checking each is `i % 251`.
static bool read_at(cilent_reader *r, uint64_t offset, size_t len) {
  uint8_t *data = malloc(len);
  size_t done = 0;
  while (done < len) {
    size_t got = 0;
    if (cilent_reader_read(r, offset + done, data + done, len - done, &got) || !got) break;
    done += got;
  }
  bool ok = done == len;
  for (size_t i = 0; ok && i < len; i++) ok = data[i] == (offset + i) % 251;
  free(data);
  return ok;
}

static void *stop_later(void *r) {
  struct timespec wait = {0, 200 * 1000 * 1000};
  nanosleep(&wait, nullptr);
  cilent_reader_stop(r);
  return nullptr;
}

static int check(const char *path) {
  constexpr uint64_t size = 5'000'000;
  cilent_reader *r = reader_of(path);
  uint64_t len = 0;
  const char *type = nullptr;
  EXPECT(cilent_reader_open(r, &len, &type) == CILENT_OK, "opens");
  EXPECT(len == size, "knows the length");
  EXPECT(type && !strcmp(type, "video/mp4"), "knows the type");
  EXPECT(read_at(r, 0, 300'000), "reads the start");
  EXPECT(read_at(r, 300'000, 200'000), "reads on");
  EXPECT(read_at(r, 4'000'000, 100'000), "jumps ahead");
  EXPECT(read_at(r, 1'000, 5'000), "jumps back");
  EXPECT(read_at(r, size - 10, 10), "reads the end");
  size_t got = 1;
  uint8_t byte;
  EXPECT(cilent_reader_read(r, size, &byte, 1, &got) == CILENT_OK && got == 0, "ends");
  cilent_reader_free(r);
  return 0;
}

static long requests(void) {
  char at[256];
  snprintf(at, sizeof at, "%s/requests", getenv("CILENT_TEST_URL"));
  cilent_client client = cilent_curl();
  cilent_response response = {};
  char *message = nullptr;
  long n = -1;
  if (cilent_send(&client, &(cilent_request){.url = at}, &response, &message) == CILENT_OK) {
    char count[32] = {};
    memcpy(count, response.body, response.body_len < 31 ? response.body_len : 31);
    n = strtol(count, nullptr, 10);
  }
  cilent_response_dispose(&response);
  free(message);
  cilent_client_release(&client);
  return n;
}

// two places read in turn keep a transfer each rather than taking the other's.
static int interleave(void) {
  long before = requests();
  cilent_reader *r = reader_of("/file/5000000");
  uint64_t len = 0;
  const char *type = nullptr;
  EXPECT(cilent_reader_open(r, &len, &type) == CILENT_OK, "opens");
  for (uint64_t i = 0; i < 20; i++) {
    EXPECT(read_at(r, i * 20'000, 20'000), "reads the start");
    EXPECT(read_at(r, 4'000'000 + i * 20'000, 20'000), "reads further");
  }
  EXPECT(read_at(r, 1'500'000, 20'000), "reads well past the start");
  EXPECT(read_at(r, 0, 20'000), "the start stays");
  EXPECT(cilent_reader_held(r, 0) >= 256 * 1024, "holds the start");
  EXPECT(cilent_reader_held(r, 3'000'000) == 3'000'000, "holds nothing in between");
  cilent_reader_free(r);
  EXPECT(requests() - before == 3, "one transfer for each place");
  return 0;
}

typedef struct {
  cilent_reader *reader;
  uint64_t at;
  bool ok;
} place;

static void *read_place(void *user) {
  place *p = user;
  p->ok = true;
  for (uint64_t i = 0; i < 15 && p->ok; i++) p->ok = read_at(p->reader, p->at + i * 20'000, 20'000);
  return nullptr;
}

// more places read at once than there are lanes: none takes the lane another read waits on, which had them take
// each other's forever.
static int crowd(void) {
  cilent_reader *r = reader_of("/file/5000000");
  uint64_t len = 0;
  const char *type = nullptr;
  EXPECT(cilent_reader_open(r, &len, &type) == CILENT_OK, "opens");
  place places[6];
  pthread_t threads[6];
  for (size_t i = 0; i < 6; i++) {
    places[i] = (place){.reader = r, .at = 500'000 + i * 800'000};
    pthread_create(&threads[i], nullptr, read_place, &places[i]);
  }
  for (size_t i = 0; i < 6; i++) {
    pthread_join(threads[i], nullptr);
    EXPECT(places[i].ok, "reads every place");
  }
  cilent_reader_free(r);
  return 0;
}

int main(void) {
  if (check("/file/5000000") || check("/whole/5000000") || interleave() || crowd()) return 1;

  cilent_reader *r = reader_of("/stall");
  uint64_t len = 0;
  const char *type = nullptr;
  EXPECT(cilent_reader_open(r, &len, &type) == CILENT_OK && len == 1'000'000, "opens a stalling file");
  EXPECT(read_at(r, 0, 1000), "reads what came");
  pthread_t thread;
  pthread_create(&thread, nullptr, stop_later, r);
  size_t got = 0;
  uint8_t byte;
  EXPECT(cilent_reader_read(r, 2000, &byte, 1, &got) == CILENT_ERROR_CANCELLED, "a stop ends a waiting read");
  pthread_join(thread, nullptr);
  cilent_reader_free(r);

  r = reader_of("/missing");
  EXPECT(cilent_reader_open(r, &len, &type) == CILENT_ERROR_INVALID_REQUEST, "a 404 is no file");
  cilent_reader_free(r);

  puts("ok");
  return 0;
}
