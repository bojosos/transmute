/* Project-authored (MIT) header declaring curl's vtls_spack.c helpers. */
#ifndef ALCHEMY_LIBCURL_VTLS_VTLS_SPACK_H
#define ALCHEMY_LIBCURL_VTLS_VTLS_SPACK_H

#include <stddef.h>

struct Curl_easy;
struct Curl_ssl_session;
struct dynbuf;

CURLcode Curl_ssl_session_pack(struct Curl_easy *data, struct Curl_ssl_session *s, struct dynbuf *buf);
CURLcode Curl_ssl_session_unpack(struct Curl_easy *data, const void *bufv, size_t buflen, struct Curl_ssl_session **ps);

#endif /* ALCHEMY_LIBCURL_VTLS_VTLS_SPACK_H */
