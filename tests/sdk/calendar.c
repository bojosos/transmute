#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <xlocale.h>

int main(void) {
    struct tm tm = {0};
    char *tail = strptime("+2010 tail", "%Y", &tm);
    if (!tail || strcmp(tail, "0 tail") || tm.tm_year != 201 - 1900) return 1;
    tail = strptime("-2-1!", "%C%y", &tm);
    if (!tail || strcmp(tail, "!") || tm.tm_year != -201 - 1900) return 2;
    tail = strptime("69 19", "%y %C", &tm);
    if (!tail || *tail || tm.tm_year != 69) return 3;
    if (strptime("214748364812345", "%15Y", &tm) ||
        strptime("9223372036854775808", "%s", &tm) ||
        strptime("-9223372036854775809", "%s", &tm)) return 4;
    if (!strptime("-1", "%s", &tm) || tm.tm_year != 69 || tm.tm_mon != 11 ||
        tm.tm_mday != 31 || tm.tm_hour != 23 || tm.tm_min != 59 || tm.tm_sec != 59) return 5;
    locale_t locale = newlocale(LC_TIME_MASK, "C", NULL);
    if (!locale) return 6;
    tail = strptime_l("2000 060 12:34:56 UTC", "%Y %j %T %Z", &tm, locale);
    freelocale(locale);
    if (!tail || *tail || tm.tm_mon != 1 || tm.tm_mday != 29 || tm.tm_wday != 2 ||
        tm.tm_yday != 59 || tm.tm_hour != 12 || tm.tm_min != 34 || tm.tm_sec != 56) return 7;
    char date[128];
    if (!asctime_r(&tm, date) || strcmp(date, "Tue Feb 29 12:34:56 2000\n")) return 8;
    if (timegm(&tm) != 951827696) return 9;
    tzset();
    const time_t epoch = 0;
    if (!localtime_r(&epoch, &tm) || !strftime(date, sizeof date, "%Z %Y", &tm)) return 10;
    const int year = tm.tm_year;
    tm.tm_year = 0;
    tail = strptime(date, "%Z %Y", &tm);
    if (!tail || *tail || tm.tm_year != year) return 11;
    if (strptime("not a date", "%Q", &tm)) return 12;
    puts("SDK calendar passed");
    return 0;
}
