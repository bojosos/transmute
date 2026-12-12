#include <ctype.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vis.h>
#include <wchar.h>
#include <xlocale.h>

int main(void) {
    if (!setlocale(LC_CTYPE, "C") || wcwidth(0x754c) != -1 || wcwidth(0) || wcwidth(9) != -1) return 1;
    if (digittoint('7') != 7 || digittoint('A') != 10 || digittoint('f') != 15 || digittoint('z')) return 2;
    const wchar_t row[] = {'e', 0x301, 0x754c, 0x1f642, '\n', 0};
    if (!setlocale(LC_CTYPE, "en_US.UTF-8") || wcwidth(row[1]) || wcwidth(row[2]) != 2 ||
        wcwidth(row[3]) != 2 || wcswidth(row, 4) != 5 || wcswidth(row, 5) != -1) return 3;
    char source[256], escaped[sizeof source * 4 + 1], decoded[sizeof source + 1];
    for (int i = 0; i < 256; ++i) source[i] = (char)i;
    if (strsnvisx(escaped, sizeof escaped, source, sizeof source, VIS_OCTAL | VIS_NOLOCALE, ":") < 0 ||
        !strstr(escaped, "\\072") || strnunvis(decoded, sizeof decoded, escaped) != 256 ||
        memcmp(decoded, source, sizeof source) || decoded[256]) return 4;
    char small[5] = {0, 0, 0, 0, '!'};
    if (strnvisx(small, 4, "\0", 1, VIS_OCTAL) != -1 || small[4] != '!') return 5;
    if (strnunvis(decoded, sizeof decoded, "\\x1z\\x2") != 3 || memcmp(decoded, "\1z\2", 4)) return 6;
    int state = 0;
    char ch = 0;
    /* A pending escape returns zero. An escaped newline produces no character. */
    if (unvis(&ch, '\\', &state, 0) || unvis(&ch, '7', &state, 0) ||
        unvis(&ch, 0, &state, UNVIS_END) != UNVIS_VALID || ch != 7 ||
        unvis(&ch, '\\', &state, 0) || unvis(&ch, '\n', &state, 0) != UNVIS_NOCHAR) return 7;
    if (strnvis(escaped, sizeof escaped, "\xc3\xa9\n", VIS_CSTYLE | VIS_NL) != 4 ||
        strcmp(escaped, "\xc3\xa9\\n")) return 8;
    locale_t local = newlocale(LC_ALL_MASK, "C", NULL);
    if (!local || MB_CUR_MAX_L(local) != 1 || MB_CUR_MAX != 4 || __mb_cur_max != 4) return 9;
    locale_t previous = uselocale(local);
    if (!previous || MB_CUR_MAX != 1 || __mb_cur_max != 4 || uselocale(previous) != local) return 10;
    if (newlocale(LC_MESSAGES_MASK | LC_TIME_MASK, "en_US.UTF-8", local) != local ||
        strcmp(querylocale(LC_MESSAGES_MASK, local), "en_US.UTF-8") ||
        strcmp(querylocale(LC_TIME_MASK, local), "en_US.UTF-8") ||
        strcmp(querylocale(LC_MONETARY_MASK, local), "C") || MB_CUR_MAX_L(local) != 1) return 11;
    freelocale(local);
    puts("SDK text passed");
    return 0;
}
