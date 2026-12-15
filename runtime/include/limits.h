#ifndef ALCHEMY_LIMITS_H
#define ALCHEMY_LIMITS_H
/* With -I the compiler's limits follow us. With -isysroot Clang has
   already included this file from its own limits.h. */
#if __has_include_next(<limits.h>)
#include_next <limits.h>
#endif
#define PATH_MAX 1024
#define NAME_MAX 255
#undef PIPE_BUF
#define PIPE_BUF 512
#undef MB_LEN_MAX
#define MB_LEN_MAX 6
#define NL_MSGMAX 32767
#define NL_SETMAX 255
#define NL_TEXTMAX 2048
#define _POSIX_SEM_NSEMS_MAX 256
#define _POSIX_SEM_VALUE_MAX 32767
#define SEM_VALUE_MAX 32767
#endif
