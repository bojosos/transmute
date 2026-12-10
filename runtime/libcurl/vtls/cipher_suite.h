/* Project-authored (MIT) header declaring curl's cipher_suite.c helpers. */
#ifndef ALCHEMY_LIBCURL_VTLS_CIPHER_SUITE_H
#define ALCHEMY_LIBCURL_VTLS_CIPHER_SUITE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

uint16_t Curl_cipher_suite_lookup_id(const char *cs_str, size_t cs_len);
uint16_t Curl_cipher_suite_walk_str(const char **str, const char **end);
int Curl_cipher_suite_get_str(uint16_t id, char *buf, size_t buf_size, bool prefer_rfc);

#endif /* ALCHEMY_LIBCURL_VTLS_CIPHER_SUITE_H */
