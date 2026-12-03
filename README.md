# cilent

*Suck data from the internet.* A small HTTP client interface for C libraries, part of CiKo.

A library takes a `cilent_client`, a struct of function pointers, and sends its requests through it. It never
links an HTTP stack itself, so each platform does the networking with its own TLS, proxies and certificates:

| Platform | Client | Target |
| --- | --- | --- |
| C | `cilent_curl()` from `<cilent/curl.h>`, or your own | `cilent::curl` |
| Swift | `CilentURLSession()` | module `Cilent` |
| Kotlin | `CilentOkHttp()` | package `dev.ciko.cilent` |

TLS certificates are always verified.

## In a library

```c
#include <cilent/cilent.h>

CIFFI_CONSTRUCTOR app_client *app_client_new(const char *base_url, cilent_client http);
```

```c
cilent_header headers[] = {{.name = "Accept", .value = "application/json"}};
cilent_request request = {
  .method = CILENT_METHOD_GET,
  .url = "https://api.example.com/items",
  .headers = headers,
  .headers_count = 1,
  .follow_redirects = true,
};
cilent_response response = {};
char *message = nullptr;
if (cilent_send(&client->http, &request, &response, &message) == CILENT_OK) {
  // response.status, response.headers, response.body and response.body_len.
  cilent_response_dispose(&response);
}
free(message);
```

Release the client with `cilent_client_release` once the library no longer needs it.

```cmake
add_subdirectory(path/to/cilent cilent)
target_link_libraries(app PUBLIC cilent::cilent)
```

Set `max_response_len` to refuse large bodies: the send fails with `CILENT_ERROR_TOO_LARGE` as soon as an uncompressed `Content-Length` or the bytes received go over it, so the transfer stops early instead of buffering the whole body. The curl, URLSession and OkHttp clients all stop early, and `cilent_send` checks the body again for clients of your own that ignore the cap.

### Safer requests

A library fetching URLs its users give can lock the request down:

```c
cilent_pin pins[] = {{.host = "example.com", .address = "93.184.215.14"}};
cilent_request request = {
  .method = CILENT_METHOD_GET,
  .url = "https://example.com/feed",
  .timeout_ms = 8000,
  .connect_timeout_ms = 2000,
  .no_proxy = true,
  .protocols = CILENT_PROTOCOL_HTTPS,
  .pins = pins,
  .pins_count = 1,
};
```

- `pins` connect to the addresses given instead of resolving their host, so the addresses a library checked against private ranges are the ones it reaches, without a DNS rebinding window. A pin's port defaults to the URL's, and repeating a host gives it several addresses. A redirect to another host resolves it as usual, so a library checking addresses follows redirects itself.
- `protocols` limits the schemes of the URL and of every redirect, a refused one fails with `CILENT_ERROR_INVALID_REQUEST`. Clients only ever use `http` and `https`.
- `no_proxy` ignores the proxies of the environment, such as `http_proxy` for curl, and of the system.
- `connect_timeout_ms` bounds the connection, `timeout_ms` still bounds the whole request.

`response.url` is the URL that answered, after the redirects followed.

The curl and OkHttp clients support every option. URLSession has no connect timeout and cannot pin addresses, so `CilentURLSession` ignores `connectTimeoutMs` and refuses a request with pins.

### Streaming

From C, `cilent_stream` hands the body to a sink as it arrives instead of buffering it, to write a download to a file or hash it on the way. The response still gets the status and headers, its body stays empty. Return false from `write` to stop the transfer with `CILENT_ERROR_CANCELLED`, and `max_response_len` caps the bytes the sink sees.

```c
static bool to_file(void *userdata, const cilent_response *response, const uint8_t *data, size_t len) {
  return response->status == 200 && fwrite(data, 1, len, userdata) == len;
}

cilent_error error = cilent_stream(&client->http, &request, (cilent_sink){.userdata = file, .write = to_file},
                                   &response, &message);
```

`cilent_curl()` streams, other clients buffer the body and the sink then gets it in one chunk.

`cilent_upload` sends a body a source reads as it goes, so a large file never sits in memory. `cilent_source_fd` reads a file with `pread`, any other source fills a buffer from an offset, and a length of `CILENT_LENGTH_UNKNOWN` sends the body chunked.

```c
cilent_error error = cilent_upload(&client->http, &request, cilent_source_fd(fd, size), &response, &message);
```

Only clients streaming request bodies can upload, `cilent_curl()` does. Another client fails with `CILENT_ERROR_INVALID_REQUEST`, after sending the request without its body. The bindings do not expose streaming.

## With ciffi

cilent comes with [ciffi](../ciffi) bindings. Generate yours with `DEPENDS cilent` and the `http` param of
`app_client_new` defaults to the platform client:

```cmake
ciffi_generate(app HEADERS include/app.h NAMESPACE app DEPENDS cilent SWIFT KOTLIN_PACKAGE dev.example.app)
```

```swift
let client = AppClient(baseUrl: "https://api.example.com")   // CilentURLSession
```

```kotlin
val client = AppClient("https://api.example.com")            // CilentOkHttp
```

cilent fetches ciffi unless the parent project already provides `ciffi_generate`, from a checkout at
`../ciko-ciffi` when there is one, or the one `FETCHCONTENT_SOURCE_DIR_CIFFI` points at. The Kotlin client needs OkHttp: Android apps get it from
Gradle, JVM builds set `CILENT_OKHTTP_CLASSPATH` or turn on `CILENT_FETCH_OKHTTP`. Turn `CILENT_BINDINGS` off to
build only the C libraries.

## In C

`cilent_curl()` clients run their requests on one curl multi handle and one thread, so they share connections,
HTTP/2 streams and the certificates curl loaded. A handle each would keep about a megabyte apart. Requests with pins
or an upload use a handle of the client's own.

C programs pass `cilent_curl()`, or any client with a `send` and a `release`: WinHTTP, libsoup, an existing curl
handle or a test double. `send` blocks, so call the library from a worker thread in an event loop.

```c
static cilent_error my_send(void *userdata, const cilent_request *request, cilent_response *response,
                            char **message) {
  // fill response with malloc'd headers and body, or return an error with an owned message.
}

app_client *client = app_client_new(url, (cilent_client){.userdata = ctx, .send = my_send, .release = my_release});
```

To stream, `send` asks `cilent_request_sink(request)` for the sink of the request and writes the body to it instead of the response. It gets null for a plain `cilent_send`, and for a request it did not receive itself. Likewise `cilent_request_source(request)` gives the source of an upload, whose reads stay within its length.

A file read at any offset, as a media player reads one, is a `cilent_reader` from `<cilent/reader.h>`. It streams
a ranged GET from where the reads are, holds a megabyte ahead of them, and sends a new range when a read lands far
from it. Reads far apart, such as the start, the index at the end and where a video plays, keep a transfer each, three
at most, and the first 256 KiB stay for the headers a player reads again and again.

```c
cilent_reader *video = cilent_reader_new(cilent_curl, &(cilent_request){.url = url, .follow_redirects = true});
uint64_t len;
const char *type;
if (cilent_reader_open(video, &len, &type) == CILENT_OK) {
  size_t got;
  cilent_reader_read(video, offset, buffer, sizeof buffer, &got);
}
cilent_reader_free(video);
```

Installed, cilent is a pair of static libraries and its headers. `<cilent/ciffi.h>` is a copy of the ciffi
markers, so C users never need ciffi.

## Build and test

```sh
cmake -S . -B build -G Ninja
ninja -C build
ctest --test-dir build
```

The tests run a local server with `python3` and check the same library from C, Swift and Kotlin.

## License

[MIT](LICENSE)
