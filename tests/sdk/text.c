#include <ctype.h>
#include <errno.h>
#include <fenv.h>
#include <langinfo.h>
#include <locale.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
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

static int check_tiny_decimals(void) {
    fenv_t saved;
    locale_t french = newlocale(LC_NUMERIC_MASK, "fr_FR.UTF-8", NULL);
    if (!french || feholdexcept(&saved) || fesetround(FE_DOWNWARD)) return 90;
    const char tiny[] = " -5,0e-324!";
    char *end = NULL;
    errno = 0;
    union { double value; uint64_t bits; } d = {strtod_l(tiny, &end, french)};
    if (d.bits != 0x8000000000000002ULL || end != tiny + sizeof tiny - 2 || errno != ERANGE ||
        fetestexcept(FE_ALL_EXCEPT) != (FE_INEXACT | FE_UNDERFLOW)) return 91;
    freelocale(french);

    if (feclearexcept(FE_ALL_EXCEPT) || fesetround(FE_UPWARD)) return 92;
    const wchar_t wide[] = L"+1.0e-999999999999999999?";
    wchar_t *tail = NULL;
    errno = 0;
    union { float value; uint32_t bits; } f = {wcstof(wide, &tail)};
    if (f.bits != 1 || tail != wide + sizeof wide / sizeof *wide - 2 || errno != ERANGE ||
        fetestexcept(FE_ALL_EXCEPT) != (FE_INEXACT | FE_UNDERFLOW) || fesetenv(&saved)) return 93;
    return 0;
}

static int check_vis(void) {
    char out[32], decoded[8];
    if (svis(out, ':', VIS_OCTAL, 0, ":") != out + 4 || strcmp(out, "\\072")) return 35;
    memset(out, '!', sizeof out);
    errno = 0;
    if (snvis(out, 4, ':', VIS_OCTAL, 0, ":") || errno != ENOSPC || out[4] != '!' ||
        snvis(out, 5, ':', VIS_OCTAL, 0, ":") != out + 4 || strcmp(out, "\\072") || out[5] != '!') return 36;
    char *allocated = NULL;
    if (stravis(&allocated, "a\tb", VIS_TAB | VIS_CSTYLE) != 4 ||
        !allocated || strcmp(allocated, "a\\tb")) return 37;
    free(allocated);
    int byte_mode = 0;
    if (strenvisx(out, sizeof out, "\xc3\xa9", 2, VIS_SAFE, &byte_mode) != 2 ||
        byte_mode || strcmp(out, "\xc3\xa9")) return 38;
    if (strsenvisx(out, sizeof out, "a:\0", 3, VIS_NOLOCALE | VIS_OCTAL, ":", &byte_mode) != 9 ||
        !byte_mode || strcmp(out, "a\\072\\000") ||
        strnunvisx(decoded, 4, out, 0) != 3 || memcmp(decoded, "a:\0", 4)) return 39;
    errno = 0;
    decoded[3] = '!';
    if (strnunvis(decoded, 3, out) != -1 || errno != ENOSPC || decoded[3] != '!') return 40;
    if (strunvisx(decoded, "%41%2", VIS_HTTP1808) != 2 || memcmp(decoded, "A\2", 3) ||
        strunvis(decoded, "\\:\\&") != 2 || strcmp(decoded, ":&")) return 41;
    if (strnunvisx(decoded, sizeof decoded, "A=\r\n=3D", VIS_MIMESTYLE) != 2 || strcmp(decoded, "A=")) return 42;
    errno = 0;
    if (strunvisx(decoded, "=2a", VIS_MIMESTYLE) != -1 || errno != EINVAL) return 43;
    return 0;
}

static void put32(unsigned char *p, unsigned value) {
    p[0] = (unsigned char)(value >> 24);
    p[1] = (unsigned char)(value >> 16);
    p[2] = (unsigned char)(value >> 8);
    p[3] = (unsigned char)value;
}

static int save_table(const char *path, const unsigned char *table, size_t size) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t written = fwrite(table, 1, size, f);
    return fclose(f) == 0 && written == size;
}

static int check_legacy_collation(void) {
    char directory[] = "/tmp/alchemy-collate-XXXXXX", path[96], left[64], right[64];
    if (!mkdtemp(directory)) return 83;
    snprintf(path, sizeof path, "%s/LC_COLLATE", directory);
    const char *name = directory + 5;
    // Two forward levels. 'x' expands to "ab", and the chain "ch" sorts
    // before 'a' while an ordinary 'c' sorts after it.
    enum { fixed = 38 + 256 * 8 };
    unsigned char table[fixed + 2 * 44 + 48] = "1.1A\n";
    table[10] = table[11] = 1;
    table[13] = 0x22;
    put32(table + 30, 1);
    for (unsigned level = 0; level < 2; ++level) {
        put32(table + 22 + level * 4, 1);
        for (unsigned i = 1; i < 256; ++i) put32(table + 38 + i * 8 + level * 4, i);
        unsigned char *subst = table + fixed + level * 44;
        put32(subst, 'x');
        put32(subst + 4, 'a');
        put32(subst + 8, 'b');
    }
    unsigned char *chain = table + fixed + 88;
    put32(chain, 'c'); put32(chain + 4, 'h');
    put32(chain + 40, 3); put32(chain + 44, 4);
    if (!save_table(path, table, sizeof table) || setenv("PATH_LOCALE", "/tmp", 1) ||
        !setlocale(LC_COLLATE, name) || strcmp(setlocale(LC_COLLATE, NULL), name)) return 84;
    if (strcoll("ch", "a") >= 0 || strcoll("c", "a") <= 0 || strcoll("ax", "aab") ||
        wcscoll(L"x", L"ab") || strxfrm(left, "x", sizeof left) >= sizeof left ||
        strxfrm(right, "ab", sizeof right) >= sizeof right || !left[0] || strcmp(left, right)) return 85;
    locale_t local = newlocale(LC_COLLATE_MASK, name, NULL);
    if (!local || strcmp(querylocale(LC_COLLATE_MASK, local), name)) return 86;
    locale_t copy = duplocale(local);
    freelocale(local);
    // Do not partially install a truncated or oversized table. A live locale
    // must keep its immutable data after the file has been replaced or removed.
    if (!save_table(path, table, sizeof table - 1) || setlocale(LC_COLLATE, name) ||
        strcmp(setlocale(LC_COLLATE, NULL), name) || strcoll("x", "ab")) return 87;
    put32(table + 30, ~0u);
    if (!save_table(path, table, sizeof table) || newlocale(LC_COLLATE_MASK, name, NULL) ||
        unlink(path) || rmdir(directory) || unsetenv("PATH_LOCALE") || !setlocale(LC_COLLATE, "C")) return 88;
    if (!copy || !strcoll("x", "ab") || strcoll_l("x", "ab", copy) || wcscoll_l(L"ch", L"a", copy) >= 0)
        return 89;
    freelocale(copy);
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
    if (unvis(&ch, '\\', &state, 0) != UNVIS_NOCHAR || unvis(&ch, '7', &state, 0) != UNVIS_NOCHAR ||
        unvis(&ch, 0, &state, UNVIS_END) != UNVIS_VALID || ch != 7 ||
        unvis(&ch, '\\', &state, 0) != UNVIS_NOCHAR || unvis(&ch, '\n', &state, 0) != UNVIS_NOCHAR) return 7;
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
    if (newlocale(LC_MESSAGES_MASK, "de_DE.ISO8859-1", local) != local ||
        strcmp(nl_langinfo_l(YESSTR, local), "ja") || strcmp(nl_langinfo_l(NOSTR, local), "nein") ||
        !strchr(nl_langinfo_l(YESEXPR, local), 'j') || strcmp(nl_langinfo_l(CODESET, local), "US-ASCII"))
        return 81;
    if (rpmatch("ja") != -1 || uselocale(local) != previous || rpmatch("Ja\n") != 1 ||
        rpmatch("yes") != 1 || rpmatch("nein") || rpmatch(" j") != -1 ||
        strcmp(nl_langinfo(YESSTR), "ja") || uselocale(previous) != local || rpmatch("j") != -1)
        return 82;
    freelocale(local);
    if (status) return status;
    status = check_tiny_decimals();
    if (status) return status;
    status = check_vis();
    if (status) return status;
    status = check_legacy_collation();
    if (status) return status;
    puts("SDK text passed");
    return 0;
}
