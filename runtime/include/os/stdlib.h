#ifndef ALCHEMY_OS_STDLIB_H
#define ALCHEMY_OS_STDLIB_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
uint64_t os_simple_hash(const void *, size_t);
uint64_t os_simple_hash_with_seed(const void *, size_t, uint64_t);
uint64_t os_simple_hash_string(const char *);
uint64_t os_simple_hash_string_with_seed(const char *, uint64_t);
#ifdef __cplusplus
}
#endif
#endif
