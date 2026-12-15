#ifndef ALCHEMY_SYS_TIME_H
#define ALCHEMY_SYS_TIME_H
#include "../alchemy_c.h"
#ifdef __cplusplus
extern "C" {
#endif
struct itimerval { struct timeval it_interval; struct timeval it_value; };
#define ITIMER_REAL 0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF 2
int getitimer(int, struct itimerval *);
int setitimer(int, const struct itimerval *, struct itimerval *);
int utimes(const char*, const struct timeval[2]);
int lutimes(const char*, const struct timeval[2]);
int futimes(int, const struct timeval[2]);
#ifdef __cplusplus
}
#endif
#endif
