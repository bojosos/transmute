#include "alchemy_c.h"
#ifndef ALCHEMY_STDLIB_H
#define ALCHEMY_STDLIB_H
#if __has_feature(modules)
#define MB_CUR_MAX (___mb_cur_max())
#elif !defined(MB_CUR_MAX)
#define MB_CUR_MAX __mb_cur_max
#endif
#ifdef __cplusplus
extern "C" {
#endif
extern int __mb_cur_max;
int ___mb_cur_max(void);
int mblen(const char*, size_t);
#ifndef ALCHEMY_WCHAR_H
int mbtowc(wchar_t*, const char*, size_t);
int wctomb(char*, wchar_t);
size_t mbstowcs(wchar_t*, const char*, size_t);
size_t wcstombs(char*, const wchar_t*, size_t);
#endif
void _Exit(int) __attribute__((noreturn));
int at_quick_exit(void (*)(void));
int rpmatch(const char *);
void quick_exit(int) __attribute__((noreturn));
char *mktemp(char *);
char *mkdtemp(char *);
char *mkdtemps(char *, int);
int mkstemp(char *);
int mkstemps(char *, int);
int mkostemp(char *, int);
int mkostemps(char *, int, int);
int posix_openpt(int);
int grantpt(int);
int unlockpt(int);
char *ptsname(int);
int ptsname_r(int, char *, size_t);
/* Darwin passes the context before the two records in _r comparators. */
void qsort_r(void *, size_t, size_t, void *, int (*)(void *, const void *, const void *));
void psort(void *, size_t, size_t, int (*)(const void *, const void *));
void psort_r(void *, size_t, size_t, void *, int (*)(void *, const void *, const void *));
int heapsort(void *, size_t, size_t, int (*)(const void *, const void *));
#ifdef __BLOCKS__
void qsort_b(void *, size_t, size_t, int (^)(const void *, const void *));
void psort_b(void *, size_t, size_t, int (^)(const void *, const void *));
int heapsort_b(void *, size_t, size_t, int (^)(const void *, const void *));
#endif
const char *getprogname(void);
void setprogname(const char *);
#ifdef __cplusplus
}
#endif
#endif
