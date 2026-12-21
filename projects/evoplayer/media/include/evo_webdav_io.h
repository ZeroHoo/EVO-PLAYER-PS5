#ifndef EVO_WEBDAV_IO_H
#define EVO_WEBDAV_IO_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 1 if url starts with "webdav://" or "webdavs://", else 0. */
int evo_webdav_is_url(const char *url);

/*
 * Translates a webdav:// or webdavs:// media URL into a playable http(s):// URL
 * plus optional HTTP request headers ("Authorization: Basic ...\r\n").
 *
 * Performs a bounded non-redirecting HEAD (falling back to Range: bytes=0-0 GET)
 * probe before playback:
 *  - On 200/206: keeps the origin http(s):// URL and Authorization header.
 *  - On 301/302/303/307/308: follows up to 5 hops; if the final target is on a
 *    different host/port/scheme (e.g., Alist 302 redirecting to Aliyun/Quark/OSS),
 *    strips Authorization so the CDN does not reject the stream with 400/403.
 *
 * Returns 0 on success (out_http_url populated; out_headers empty or "\r\n"-terminated),
 * or -1 on invalid URL / buffer too small.
 */
int evo_webdav_resolve_stream(const char *webdav_url,
                              char *out_http_url, size_t out_url_cap,
                              char *out_headers, size_t out_headers_cap);

#ifdef __cplusplus
}
#endif

#endif /* EVO_WEBDAV_IO_H */
