#include <ctype.h>
#include <locale.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vis.h>
#include <wchar.h>
#include <xlocale.h>

_Static_assert(sizeof(regex_t) == 32 && offsetof(regex_t, re_endp) == 16 &&
               sizeof(regmatch_t) == 16, "Darwin LP64 regex ABI");

static int check_regex(locale_t byte_locale) {
    regex_t re = {0};
    regmatch_t match[3];
    if (regcomp(&re, "^(foo)\\1\\0$", REG_EXTENDED) || re.re_nsub != 1 ||
        regexec(&re, "foofoo0", 0, NULL, 0) != REG_NOMATCH ||
        regexec(&re, "foo10", 3, match, 0) || match[1].rm_so || match[1].rm_eo != 3 ||
        match[2].rm_so != -1 || match[2].rm_eo != -1) return 20;
    regfree(&re);
    if (regcomp(&re, "^\\([a-z]\\)\\1\\0$", REG_NOSUB) ||
        regexec(&re, "qq0", 1, NULL, 0) || regexec(&re, "qr0", 0, NULL, 0) != REG_NOMATCH) return 21;
    regfree(&re);
    if (regcomp(&re, "^\\\\1$", REG_EXTENDED) || regexec(&re, "\\1", 0, NULL, 0)) return 22;
    regfree(&re);

    const char pattern[] = "^([a-z]+)$ignored";
    re.re_endp = pattern + 10;
    if (regcomp(&re, pattern, REG_EXTENDED | REG_PEND)) return 23;
    match[0] = (regmatch_t){2, 5};
    if (regexec(&re, "x\0abc!", 2, match, REG_STARTEND) ||
        match[0].rm_so != 2 || match[1].rm_so != 2 || match[1].rm_eo != 5) return 24;
    match[0] = (regmatch_t){-1, 0};
    if (regexec(&re, "abc", 1, match, REG_STARTEND) != REG_INVARG) return 25;
    regfree(&re);
    if (regncomp(&re, "[\0K]x", 4, REG_LITERAL | REG_ICASE) ||
        regnexec(&re, "a[\0k]b", 6, 2, match, 0) || match[0].rm_so != 1 ||
        match[0].rm_eo != 5 || match[1].rm_so != -1) return 26;
    regfree(&re);
    if (regncomp(&re, "([a-z]+)!", 8, REG_EXTENDED) ||
        regnexec(&re, "0abcz", 3, 2, match, 0) || match[1].rm_so != 1 || match[1].rm_eo != 3) return 27;
    match[0] = (regmatch_t){1, 1};
    if (regnexec(&re, "0abcz", 3, 2, match, REG_STARTEND) ||
        match[1].rm_so != 1 || match[1].rm_eo != 4) return 31;
    regfree(&re);
    if (regcomp(&re, "a{256}", REG_EXTENDED) != REG_BADMAX ||
        regcomp(&re, "a\\", REG_EXTENDED) != REG_EESCAPE) return 28;
    char name[16];
    if (regerror(REG_ITOA | REG_BADMAX, &re, name, 5) != sizeof("REG_BADMAX") ||
        strcmp(name, "REG_")) return 29;
    re.re_endp = "REG_BADMAX";
    if (regerror(REG_ATOI, &re, name, sizeof(name)) != 3 || strcmp(name, "18")) return 30;
    if (regcomp(&re, "\\\xfc", REG_BASIC) != REG_ILLSEQ ||
        regncomp(&re, "\xc3\xa9", 1, REG_LITERAL) != REG_ILLSEQ ||
        regcomp(&re, "\xc3\xa9", REG_LITERAL) || regexec(&re, "\xc3\xa9", 1, match, 0) ||
        match[0].rm_so || match[0].rm_eo != 2) return 32;
    locale_t previous = uselocale(byte_locale);
    if (!previous || regexec(&re, "\xff", 0, NULL, 0) != REG_ILLSEQ) return 33;
    regfree(&re);
    if (regcomp(&re, "\xff", REG_LITERAL) || uselocale(previous) != byte_locale ||
        regexec(&re, "\xff", 0, NULL, 0)) return 34;
    regfree(&re);
    return 0;
}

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
    int status = check_regex(local);
    freelocale(local);
    if (status) return status;
    puts("SDK text passed");
    return 0;
}
