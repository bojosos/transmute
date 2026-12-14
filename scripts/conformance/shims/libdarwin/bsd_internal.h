#ifndef ALCHEMY_CONFORMANCE_BSD_INTERNAL_H
#define ALCHEMY_CONFORMANCE_BSD_INTERNAL_H

/* Libc's darwin_bsd.c includes libdarwin/bsd.c directly. Supply only the
 * prerequisites of that file, without the private Mach, trace, BSM and
 * launchd headers pulled in by the library-wide internal.h. The public
 * os/bsd.h and the entire parser still come from the pinned Libc release. */
#define __DARWIN_INTERNAL_H
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <struct.h>
#include <sys/sysctl.h>
#include <os/bsd.h>

/* All of bsd.c's scoped allocations are char * owned by the caller. */
static inline void conformance_free_string(char **value) { free(*value); }
#define __os_free __attribute__((cleanup(conformance_free_string)))

#endif
