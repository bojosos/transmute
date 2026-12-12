#ifndef ALCHEMY_LIMITS_H
#define ALCHEMY_LIMITS_H
/* With -I the compiler's limits follow us. With -isysroot Clang has
   already included this file from its own limits.h. */
#if __has_include_next(<limits.h>)
#include_next <limits.h>
#endif
#define PATH_MAX 1024
#define NAME_MAX 255
#undef MB_LEN_MAX
#define MB_LEN_MAX 6
#endif
