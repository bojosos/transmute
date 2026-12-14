#ifndef ALCHEMY_STDIO_H
#define ALCHEMY_STDIO_H
#include "alchemy_c.h"
#ifdef __cplusplus
extern "C" {
#endif
extern const int sys_nerr;
extern const char* const sys_errlist[];
#define P_tmpdir "/var/tmp/"
char *tempnam(const char *, const char *);
FILE* fmemopen(void*, size_t, const char*);
FILE* open_memstream(char**, size_t*);
FILE* funopen(const void*, int (*)(void*, char*, int), int (*)(void*, const char*, int),
              fpos_t (*)(void*, fpos_t, int), int (*)(void*));
#define fropen(cookie, readfn) funopen((cookie), (readfn), NULL, NULL, NULL)
#define fwopen(cookie, writefn) funopen((cookie), NULL, (writefn), NULL, NULL)
#ifdef __cplusplus
}
#endif
#endif
