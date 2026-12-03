#ifndef CILENT_READER_H
#define CILENT_READER_H

#include "cilent.h"

#ifdef __cplusplus
extern "C" {
#endif

// a file behind an url read at any offset, as a media player reads one: a GET streamed from where the reads are,
// sent again with a range when a read lands far from it. reads far apart, the start, the index at the end and where
// it plays, each get a transfer of their own, three at most, and the first 256 KiB stay for the headers read again.
typedef struct cilent_reader cilent_reader;

// a reader of what `request` gets, through a client `make` gives each of its transfers, such as cilent_curl. the
// url, the headers, the redirects, the proxy, the schemes and the connect timeout are copied, the rest is ignored:
// every request is a GET for a range of the file. the first one starts at once, on a thread of its own.
cilent_reader *cilent_reader_new(cilent_client (*make)(void), const cilent_request *request);

// waits for the first response: the length of the file in bytes, and its content-type, null when it has none, which
// lives as long as the reader. CILENT_ERROR_INVALID_REQUEST when the status is not a success or the length is not
// known.
cilent_error cilent_reader_open(cilent_reader *reader, uint64_t *len, const char **type);

// waits for some of the `cap` bytes at `offset` and copies them to `data`, setting `*got`, zero at the end.
cilent_error cilent_reader_read(cilent_reader *reader, uint64_t offset, uint8_t *data, size_t cap, size_t *got);

// how far the bytes from `offset` already came without a gap, `offset` when none did. it never waits.
uint64_t cilent_reader_held(cilent_reader *reader, uint64_t offset);

// makes the calls waiting fail with CILENT_ERROR_CANCELLED, and every one after. from any thread.
void cilent_reader_stop(cilent_reader *reader);

// frees the reader once no call runs on it. the transfers still running stop on their own soon after
// and free the rest.
void cilent_reader_free(cilent_reader *reader);

#ifdef __cplusplus
}
#endif

#endif
