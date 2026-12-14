/* The Darwin linker supplies this symbol at the header of the main image. */
#pragma once
#include <mach-o/loader.h>

#ifdef __cplusplus
extern "C" {
#endif
extern const struct mach_header_64 _mh_execute_header;
#ifdef __cplusplus
}
#endif
