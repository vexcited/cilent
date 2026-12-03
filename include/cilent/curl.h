// the libcurl implementation of cilent_client, for c programs.
#ifndef CILENT_CURL_H
#define CILENT_CURL_H

#include "cilent.h"

#ifdef __cplusplus
extern "C" {
#endif

// a client whose requests run on one curl multi handle shared by every client, on a thread of its own, so they share
// connections, http/2 streams and the certificates curl read. a request with pins or an upload uses a handle of the
// client's own instead. released with cilent_client_release or by the library given it.
cilent_client cilent_curl(void);

#ifdef __cplusplus
}
#endif

#endif
