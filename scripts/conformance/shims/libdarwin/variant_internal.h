/* The upstream test includes libdarwin/variant.c directly. Supply its
 * missing declarations, leaving all variant checks and system calls live. */
#pragma once
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

extern bool _os_xbs_chrooted;

/* Libc's private allocation macro requires a successful string copy. */
static inline char *os_strdup(const char *source) {
    char *result = strdup(source);
    if (!result) abort();
    return result;
}
