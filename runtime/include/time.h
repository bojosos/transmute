#ifndef ALCHEMY_TIME_H
#define ALCHEMY_TIME_H
#include "alchemy_c.h"
#ifdef __cplusplus
extern "C" {
#endif
char* strptime(const char*, const char*, struct tm*);
char* asctime_r(const struct tm*, char*);
char* ctime_r(const time_t*, char*);
time_t timegm(struct tm*);
time_t timeoff(struct tm*, long);
void tzset(void);
extern char* tzname[2];
extern long timezone;
extern int daylight;
#ifdef __cplusplus
}
#endif
#endif
