/* Only Libc tests/fflush.c uses this preinclude. Load the Darwin headers
 * and upstream hook helper with the actual platform definitions, including
 * the stat declarations needed by ftell_feof. */
#include <TargetConditionals.h>
#include <sys/stat.h>
#include <unistd.h>
#include <darwintest.h>
#include <darwintest_utils.h>
#include "libc_hooks_helper.h"

/* The sole TARGET_OS_OSX block in fflush.c is the hdiutil fixture.
 * Exclude it from both the runnable program and T_DECL discovery. */
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 0
