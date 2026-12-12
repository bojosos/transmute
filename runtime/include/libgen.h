#ifndef ALCHEMY_LIBGEN_H
#define ALCHEMY_LIBGEN_H
#include <limits.h>
#ifdef __cplusplus
extern "C" {
#endif
char *basename(char *);
char *dirname(char *);
char *basename_r(const char *, char *);
char *dirname_r(const char *, char *);
#ifdef __cplusplus
}
#endif
#endif
