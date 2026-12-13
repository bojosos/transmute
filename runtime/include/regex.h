#ifndef ALCHEMY_REGEX_H
#define ALCHEMY_REGEX_H

#include <stddef.h>

/* Darwin LP64 offsets are signed, including the -1 marker for an absent group. */
typedef long long regoff_t;
typedef struct {
    int re_magic;
    size_t re_nsub;
    const char *re_endp;
    struct re_guts *re_g;
} regex_t;
typedef struct {
    regoff_t rm_so;
    regoff_t rm_eo;
} regmatch_t;

#define REG_BASIC       0
#define REG_EXTENDED    1
#define REG_ICASE       2
#define REG_NOSUB       4
#define REG_NEWLINE     8
#define REG_NOSPEC     16
#define REG_LITERAL    REG_NOSPEC
#define REG_PEND       32

#define REG_NOTBOL      1
#define REG_NOTEOL      2
#define REG_STARTEND    4

#define REG_ENOSYS     (-1)
#define REG_NOMATCH     1
#define REG_BADPAT      2
#define REG_ECOLLATE    3
#define REG_ECTYPE      4
#define REG_EESCAPE     5
#define REG_ESUBREG     6
#define REG_EBRACK      7
#define REG_EPAREN      8
#define REG_EBRACE      9
#define REG_BADBR      10
#define REG_ERANGE     11
#define REG_ESPACE     12
#define REG_BADRPT     13
#define REG_EMPTY      14
#define REG_ASSERT     15
#define REG_INVARG     16
#define REG_ILLSEQ     17
#define REG_BADMAX     18
#define REG_ATOI      255
#define REG_ITOA      256

#ifdef __cplusplus
extern "C" {
#endif
int regcomp(regex_t *, const char *, int);
int regncomp(regex_t *, const char *, size_t, int);
int regexec(const regex_t *, const char *, size_t, regmatch_t *, int);
int regnexec(const regex_t *, const char *, size_t, size_t, regmatch_t *, int);
size_t regerror(int, const regex_t *, char *, size_t);
void regfree(regex_t *);
#ifdef __cplusplus
}
#endif
#endif
