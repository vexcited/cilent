// the libcurl implementation of cilent_client, for c programs.
#ifndef CILENT_CURL_H
#define CILENT_CURL_H

#include "cilent.h"

#ifdef __cplusplus
extern "C" {
#endif

// a client backed by its own curl handle, released with cilent_client_release or by the library given it.
cilent_client cilent_curl(void);

#ifdef __cplusplus
}
#endif

#endif
