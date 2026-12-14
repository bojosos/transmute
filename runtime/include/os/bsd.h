#ifndef ALCHEMY_OS_BSD_H
#define ALCHEMY_OS_BSD_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The returned sysctl buffer belongs to the caller and is freed with free(). */
errno_t sysctl_get_data_np(int *, size_t, void **, size_t *);
errno_t sysctlbyname_get_data_np(const char *, void **, size_t *);

bool os_boot_arg_string_to_int(const char *, int64_t *);
bool os_parse_boot_arg_int(const char *, int64_t *);
bool os_parse_boot_arg_string(const char *, char *, size_t);
bool os_parse_boot_arg_from_buffer_int(const char *, const char *, int64_t *);
bool os_parse_boot_arg_from_buffer_string(const char *, const char *, char *, size_t);

/* Returning false stops enumeration. The strings are valid during the call. */
typedef bool (*os_boot_arg_enumerator_t)(void *, const char *, const char *, bool);
void os_enumerate_boot_args(void *, os_boot_arg_enumerator_t);
void os_enumerate_boot_args_from_buffer(const char *, void *, os_boot_arg_enumerator_t);
#ifdef __BLOCKS__
typedef bool (^os_boot_arg_enumerator_b_t)(const char *, const char *, bool);
void os_enumerate_boot_args_b(os_boot_arg_enumerator_b_t);
void os_enumerate_boot_args_from_buffer_b(const char *, os_boot_arg_enumerator_b_t);
#endif

#ifdef __cplusplus
}
#endif
#endif
