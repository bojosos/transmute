#define _DARWIN_UNLIMITED_STREAMS 1
#include <dlfcn.h>
#include <errno.h>
#include <fenv.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>
#include <xlocale.h>

static int stream_variants(void) {
    // Keep descriptor slots free while filling the normal FILE quota. Calls
    // through the header above must bind to the unlimited variants.
    FILE *(*limited_fdopen)(int, const char *) = (FILE *(*)(int, const char *))dlsym(RTLD_DEFAULT, "fdopen");
    FILE *(*limited_popen)(const char *, const char *) =
        (FILE *(*)(const char *, const char *))dlsym(RTLD_DEFAULT, "popen");
    struct rlimit saved;
    if (!limited_fdopen || !limited_popen || getrlimit(RLIMIT_NOFILE, &saved)) return 40;
    struct rlimit limit = {6, saved.rlim_max};
    int fd = dup(STDIN_FILENO);
    if (fd < 0 || setrlimit(RLIMIT_NOFILE, &limit)) return 41;
    FILE *aliases[3];
    for (int i = 0; i < 3; ++i)
        if (!(aliases[i] = limited_fdopen(fd, "r"))) return 42;
    errno = 0;
    if (limited_fdopen(fd, "r") || errno != EMFILE) return 43;
    errno = 0;
    if (limited_popen("exit 7", "r") || errno != EMFILE) return 44;
    int status;
    if (waitpid(-1, &status, WNOHANG) != -1 || errno != ECHILD) return 45;
    FILE *extra = fdopen(dup(STDIN_FILENO), "r");
    if (!extra || fclose(extra)) return 46;
    extra = fopen("/dev/null", "r");
    if (!extra || fclose(extra)) return 47;
    extra = popen("exit 7", "r");
    if (!extra || fwide(extra, 0) >= 0 || pclose(extra) != (7 << 8)) return 48;
    // Each alias owns the descriptor. Restore it between closes.
    if (fclose(aliases[0])) return 49;
    for (int i = 1; i < 3; ++i)
        if (dup2(STDIN_FILENO, fd) != fd || fclose(aliases[i])) return 50;
    return setrlimit(RLIMIT_NOFILE, &saved) ? 51 : 0;
}

static int malformed(const char *data, size_t count) {
    int fds[2];
    if (pipe(fds) || write(fds[1], data, count) != (ssize_t)count || close(fds[1])) return 0;
    FILE *input = fdopen(fds[0], "r");
    if (!input) return 0;
    errno = 0;
    int failed = fgetwc(input) == WEOF && errno == EILSEQ && ferror(input);
    rewind(input);
    return failed && !ferror(input) && !feof(input) && fclose(input) == 0;
}

static int collect(void *cookie, const char *data, int count) {
    *(unsigned *)cookie += (unsigned)count;
    return count && data[0] == 'M' ? count : -1;
}

static int memory_streams(void) {
    errno = 0;
    if (fmemopen(NULL, 8, "wb") || errno != EINVAL) return 21;
    char fixed[8] = "abc";
    FILE *fp = fmemopen(fixed, sizeof fixed, "a+");
    if (!fp || fseek(fp, 0, SEEK_SET) || fgetc(fp) != 'a' || fseek(fp, 0, SEEK_SET) ||
        fputs("d", fp) < 0 || strcmp(fixed, "abcd")) return 22;
    errno = 0;
    if (!fseeko(fp, INT64_MAX, SEEK_CUR) || errno != EOVERFLOW || ftello(fp) != 4 || fclose(fp)) return 36;

    char *bytes = NULL;
    size_t count = 0;
    fp = open_memstream(&bytes, &count);
    if (!fp || fseeko(fp, 2, SEEK_SET) || fputs("ok", fp) < 0 || fflush(fp) ||
        count != 4 || memcmp(bytes, "\0\0ok", 5)) return 23;
    if (fseeko(fp, INT64_MAX - 1, SEEK_SET)) return 24;
    errno = 0;
    if (!fseeko(fp, 2, SEEK_CUR) || errno != EOVERFLOW || ftello(fp) != INT64_MAX - 1) return 25;
    errno = 0;
    if (fputs("xy", fp) >= 0 || errno != EOVERFLOW || !ferror(fp) || ftello(fp) != INT64_MAX - 1 ||
        fclose(fp) || count != 4 || memcmp(bytes, "\0\0ok", 5)) return 37;
    free(bytes);

    wchar_t *wide = NULL;
    fp = open_wmemstream(&wide, &count);
    if (!fp || fwide(fp, 0) <= 0 || fputws(L"\u20ac\U0001f642", fp) < 0 ||
        fclose(fp) || count != 2 || wcscmp(wide, L"\u20ac\U0001f642")) return 26;
    free(wide);

    unsigned received = 0;
    fp = fwopen(&received, collect);
    if (!fp || fwrite("Mac", 1, 3, fp) != 3 || fclose(fp) || received != 3) return 27;
    return 0;
}

static int utf8_encoder_state(locale_t utf8, const char *face) {
    mbstate_t state = {0};
    wchar_t wc;
    char output[4] = "!";
    const wchar_t input[] = L"X";
    const wchar_t *wide = input;
    if (!mbsinit(NULL) || !mbsinit_l(NULL, utf8) ||
        mbrtowc(&wc, face, 2, &state) != (size_t)-2 || mbsinit(&state) ||
        mbsinit_l(&state, utf8)) return 65;
    // Darwin checks for an unfinished decode before a reset, a size
    // query, the output limit, or the validity of the next character.
    errno = 0;
    if (wcrtomb(NULL, 0, &state) != (size_t)-1 || errno != EINVAL) return 66;
    errno = 0;
    if (wcrtomb_l(output, 0xd800, &state, utf8) != (size_t)-1 ||
        errno != EINVAL || output[0] != '!') return 67;
    errno = 0;
    if (wcsnrtombs_l(NULL, &wide, 1, 0, &state, utf8) != (size_t)-1 ||
        errno != EINVAL || wide != input) return 68;
    errno = 0;
    if (wcsrtombs(output, &wide, 0, &state) != (size_t)-1 ||
        errno != EINVAL || output[0] != '!' || wide != input) return 69;
    if (mbrtowc_l(&wc, face + 2, 2, &state, utf8) != 2 || wc != 0x1f642 ||
        !mbsinit(&state) || !mbsinit_l(&state, utf8) || wcrtomb(NULL, 0, &state) != 1 ||
        wcsrtombs(NULL, &wide, 0, &state) != 1 || wide != input) return 70;
    return 0;
}

static int multibyte_conversions(void) {
    if (!setlocale(LC_CTYPE, "C") || __mb_cur_max != 1 || MB_CUR_MAX != 1) return 52;
    mbstate_t state = {0};
    wchar_t map[257], roundtrip[256];
    char bytes[256];
    for (int i = 0; i < 256; ++i) {
        const char byte = (char)i;
        if (mbrtowc(&map[i], &byte, 1, &state) != (size_t)(i != 0) || map[i] != i ||
            btowc(i) != i || wctob(map[i]) != i || wcrtomb(bytes, map[i], &state) != 1 ||
            (unsigned char)bytes[0] != i) return 53;
        if (i >= 128 && (iswalnum(i) || iswalpha(i) || iswblank(i) || iswcntrl(i) ||
                         iswdigit(i) || iswgraph(i) || iswlower(i) || iswprint(i) ||
                         iswpunct(i) || iswspace(i) || iswupper(i) || iswxdigit(i))) return 54;
    }
    map[256] = 0;
    const wchar_t *wide = map + 1;
    const char *src = bytes;
    if (wcsrtombs(bytes, &wide, sizeof bytes, &state) != 255 || wide ||
        mbsrtowcs(roundtrip, &src, 256, &state) != 255 || src ||
        memcmp(roundtrip, map + 1, sizeof roundtrip)) return 55;

    // The first unrepresentable character is outside the current output buffer.
    const wchar_t invalid[] = {L'a', 0x100, 0};
    wide = invalid;
    errno = 0;
    if (wcsnrtombs(bytes, &wide, 3, 1, &state) != 1 || wide != invalid + 1 || bytes[0] != 'a' ||
        errno || wcsrtombs(bytes, &wide, 0, &state) || wide != invalid + 1 || errno) return 56;
    if (wcsrtombs(bytes, &wide, 1, &state) != (size_t)-1 || errno != EILSEQ ||
        wide != invalid + 1 || wctob(0x100) != EOF) return 57;

    // Darwin's C codec ignores the entire state, including a partial UTF-8 character.
    locale_t utf8 = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", NULL);
    const char face[] = "\xf0\x9f\x99\x82";
    wchar_t wc;
    memset(&state, 0, sizeof state);
    if (!utf8 || mbrtowc_l(&wc, face, 1, &state, utf8) != (size_t)-2 ||
        mbsinit_l(&state, utf8) || !mbsinit(&state)) return 58;
    src = face;
    if (mbsnrtowcs(NULL, &src, sizeof face, 0, &state) != 4 || src != face ||
        mbsnrtowcs(roundtrip, &src, 1, 1, &state) != 1 || src != face + 1 ||
        roundtrip[0] != 0xf0 || wcrtomb(NULL, 0, &state) != 1 || mbsinit_l(&state, utf8)) return 64;
    if (mbrlen(face, 1, &state) != 1 || mbrtowc(&wc, face, 1, &state) != 1 || wc != 0xf0 ||
        wcrtomb(bytes, wc, &state) != 1 || mbrtowc_l(&wc, face + 1, 3, &state, utf8) != 3 ||
        wc != 0x1f642 || !mbsinit_l(&state, utf8)) return 59;

    // Implicit state belongs to a particular conversion function and locale.
    if (!setlocale(LC_CTYPE, "en_US.UTF-8") || mbrtowc_l(&wc, face, 1, NULL, utf8) != (size_t)-2 ||
        mbrlen_l("!", 1, NULL, utf8) != 1 || mbrtowc(&wc, "X", 1, NULL) != 1 || wc != 'X' ||
        mbrtowc_l(&wc, face + 1, 3, NULL, utf8) != 3 || wc != 0x1f642) return 60;
    src = face;
    const char *ascii = "a";
    if (mbsnrtowcs(roundtrip, &src, 2, 2, NULL) != 0 || src != face + 2 ||
        mbsrtowcs(roundtrip, &ascii, 2, NULL) != 1 || ascii || roundtrip[0] != L'a' ||
        mbsnrtowcs(roundtrip, &src, 3, 2, NULL) != 1 || src ||
        roundtrip[0] != 0x1f642 || roundtrip[1] != 0) return 61;
    wide = roundtrip;
    bytes[0] = '!';
    if (wcsnrtombs_l(NULL, &wide, 1, 0, NULL, utf8) != 4 || wide != roundtrip ||
        wcsrtombs_l(bytes, &wide, 3, NULL, utf8) != 0 || wide != roundtrip || bytes[0] != '!' ||
        wcsrtombs_l(bytes, &wide, sizeof face, NULL, utf8) != 4 || wide ||
        memcmp(bytes, face, sizeof face)) return 62;
    memset(bytes, 0, sizeof face);
    if (mblen_l(face, sizeof face, utf8) != 4 || wctomb_l(bytes, wc, utf8) != 4 ||
        memcmp(bytes, face, 4)) return 63;
    const int encoding = utf8_encoder_state(utf8, face);
    freelocale(utf8);
    return encoding;
}

static int packed_roundtrip(wchar_t packed, int width) {
    char source[3], output[4] = {0, 0, 0, '!'};
    for (int i = 0; i < width; ++i) source[i] = (char)(packed >> (8 * (width - i - 1)));
    mbstate_t state = {0};
    wchar_t result = -1;
    return mbtowc(&result, source, width) == width && packed == result &&
           wcrtomb(output, result, &state) == (size_t)width && !memcmp(output, source, width) &&
           output[3] == '!' && mbsinit(&state);
}

static int euc_conversions(void) {
    static const char *const names[] = {"zh_CN.eucCN", "ko_KR.eucKR", "ja_JP.eucJP"};
    for (int i = 0; i < 3; ++i) {
        const char *selected = setlocale(LC_CTYPE, names[i]);
        const int width = i == 2 ? 3 : 2;
        if (!selected || strcmp(selected, names[i]) || MB_CUR_MAX != width || __mb_cur_max != width ||
            strcmp(nl_langinfo(CODESET), strchr(names[i], '.') + 1) || btowc(0x80) != WEOF ||
            wctob(0x80) != EOF || mblen("x", 1) != 1 || mblen("", 1)) return 93;
        // Darwin uses packed codes, including low-bit and zero payload bytes.
        for (int byte = 0; byte <= 255; ++byte) {
            if (!packed_roundtrip(0xa100 | byte, 2) || !packed_roundtrip(0xfe00 | byte, 2)) return 94;
            if (width == 3 && (!packed_roundtrip(0x8e00 | byte, 2) ||
                               !packed_roundtrip(0x8f0000 | (byte << 8) | byte, 3))) return 95;
        }
        errno = 0;
        if (mbrlen("\x80", 1, NULL) != (size_t)-1 || errno != EILSEQ) return 96;
        if (width == 2 && (mbrlen("\x8e\xa1", 2, NULL) != (size_t)-1 ||
                           mbrlen("\x8f\xa1\xa1", 3, NULL) != (size_t)-1)) return 97;
        // GB2312 中, KS X 1001 가 and JIS X 0208 あ, respectively.
        const wchar_t letter[] = {0xd6d0, 0xb0a1, 0xa4a2};
        if (!iswalpha(letter[i]) || !iswprint(letter[i]) || wcwidth(letter[i]) != 2) return 110;
    }

    locale_t japanese = newlocale(LC_CTYPE_MASK, "ja_JP.eucJP", NULL);
    if (!japanese || !setlocale(LC_CTYPE, "ko_KR.eucKR") || MB_CUR_MAX_L(japanese) != 3 ||
        strcmp(nl_langinfo_l(CODESET, japanese), "eucJP")) return 98;
    // Full-width Latin B and half-width kana. A case change must map
    // back to a packed EUC character; the guest never sees a Unicode ID.
    const wchar_t columns[] = {L'x', 0xa3c2, 0x8eb6, 0};
    if (!iswupper_l(columns[1], japanese) || iswlower_l(columns[1], japanese) ||
        !iswctype_l(columns[1], wctype("upper"), japanese) || towlower_l(columns[1], japanese) != 0xa3e2 ||
        towupper_l(0xa3e2, japanese) != columns[1] || !iswalpha_l(columns[2], japanese) ||
        wcwidth_l(columns[1], japanese) != 2 || wcwidth_l(columns[2], japanese) != 1 ||
        wcswidth_l(columns, 2, japanese) != 3 || wcswidth_l(columns, 4, japanese) != 4) return 111;
    if (iswprint_l(0x8fa1, japanese) || wcwidth_l(0x8fa1, japanese) != -1 ||
        towlower_l(0x8fa1, japanese) != 0x8fa1 || wcwidth(0x8eb6) != -1) return 112;
    const char bytes[] = "\x8f\xa2\x23\x8e""Q\xa1\x21";
    const wchar_t codes[] = {0x8fa223, 0x8e51, 0xa121, 0};
    mbstate_t state = {0};
    wchar_t wc = -1, wide[4];
    char output[sizeof bytes] = {'!'};
    errno = 0;
    if (mbrtowc_l(&wc, bytes, 1, &state, japanese) != (size_t)-2 || errno != EILSEQ ||
        wc != -1 || mbsinit_l(&state, japanese)) return 99;
    errno = 0;
    if (wcrtomb_l(output, 0xa1ab, &state, japanese) != (size_t)-1 || errno != EINVAL ||
        output[0] != '!' || mbrlen_l(bytes + 1, 1, &state, japanese) != (size_t)-2 ||
        mbrtowc_l(&wc, bytes + 2, 1, &state, japanese) != 1 || wc != codes[0] ||
        !mbsinit_l(&state, japanese)) return 100;
    if (wctomb_l(output, 0x8fa1, japanese) != -1 || errno != EILSEQ ||
        wctomb(output, 0x8ea1) != -1 || errno != EILSEQ || output[0] != '!') return 101;
    const char *src = bytes;
    if (mbsnrtowcs_l(wide, &src, 2, 4, &state, japanese) || src != bytes + 2 ||
        mbsinit_l(&state, japanese) || mbsrtowcs_l(wide, &src, 4, &state, japanese) != 3 ||
        src || memcmp(wide, codes, sizeof codes)) return 102;
    const wchar_t *cursor = codes;
    if (wcsrtombs_l(output, &cursor, 2, &state, japanese) || cursor != codes || output[0] != '!' ||
        wcsnrtombs_l(output, &cursor, 4, 4, &state, japanese) != 3 || cursor != codes + 1 ||
        wcsrtombs_l(output + 3, &cursor, sizeof output - 3, &state, japanese) != 4 ||
        cursor || memcmp(output, bytes, sizeof bytes)) return 103;

    if (mbstowcs_l(NULL, bytes, 0, japanese) != 3 || wcstombs_l(NULL, codes, 0, japanese) != 7 ||
        mbtowc_l(&wc, bytes, 1, japanese) != -1 || mblen_l("A", 1, japanese) != 1 ||
        mbtowc_l(&wc, bytes + 1, 2, japanese) != 2 || wc != codes[0]) return 104;
    const locale_t previous = uselocale(japanese);
    if (!previous || MB_CUR_MAX != 3 || __mb_cur_max != 2 || MB_CUR_MAX_L(LC_GLOBAL_LOCALE) != 2 ||
        mbrtowc(&wc, bytes, 1, NULL) != (size_t)-2 || mbstowcs(wide, bytes, 4) != 3 ||
        memcmp(wide, codes, sizeof codes) || wcstombs(output, wide, sizeof output) != 7 ||
        memcmp(output, bytes, sizeof bytes) || mbrtowc(&wc, bytes + 1, 2, NULL) != 2 ||
        wc != codes[0] || uselocale(previous) != japanese || MB_CUR_MAX != 2) return 105;
    freelocale(japanese);

    if (!setlocale(LC_CTYPE, "ru_RU.UTF-8") || MB_CUR_MAX != 4 ||
        mbrtowc(&wc, "\xd0\xb0", 2, &state) != 2 || wc != 0x430 || towupper(wc) != 0x410) return 106;
    // Darwin checks the next byte's bounds even when a UTF-8 prefix
    // arrived in a previous call. A NUL cannot complete a partial rune.
    if (mbrtowc(&wc, "\xed", 1, &state) != (size_t)-2 ||
        mbrtowc(&wc, "\xa0", 1, &state) != (size_t)-1 || errno != EILSEQ) return 107;
    memset(&state, 0, sizeof state);
    if (mbrlen("\xf0", 1, &state) != (size_t)-2 ||
        mbrlen(NULL, 0, &state) != (size_t)-1 || errno != EILSEQ) return 108;
    return setlocale(LC_CTYPE, "en_US.UTF-8") ? 0 : 109;
}

static int euc_streams(void) {
    char backing[32] = {0};
    const char expected[] = "\xa1\x21\x8f\x00\xae\x8e\x42\n";
    const wchar_t rest[] = {0x8f00ae, 0x8e42, L'\n', 0};
    wchar_t result[6];
    if (!setlocale(LC_CTYPE, "ja_JP.eucJP")) return 113;
    FILE *file = fmemopen(backing, sizeof backing, "w+b");
    // The stream and the wide memory sink keep their own codec, even when
    // the calling thread switches back to the single-byte C locale.
    size_t count = 0;
    wchar_t *wide = NULL;
    FILE *sink = open_wmemstream(&wide, &count);
    char buffer[2];
    if (!file || fwide(file, 1) <= 0 || !sink || setvbuf(sink, buffer, _IOFBF, sizeof buffer) ||
        !setlocale(LC_CTYPE, "C")) return 114;
    if (fputwc(0xa121, file) != 0xa121 || fputwc(0x8f00ae, file) != 0x8f00ae ||
        fwprintf(file, L"%.1s\n", "\x8e\x42\x80") != 2 || fflush(file) ||
        ftello(file) != 8 || memcmp(backing, expected, 8)) return 115;
    if (fputws(rest, sink) < 0 || fclose(sink) || count != 3 || memcmp(wide, rest, sizeof rest)) return 116;
    free(wide);
    rewind(file);
    if (getwc(file) != 0xa121 || ungetwc(0xa122, file) != 0xa122 || ftell(file) ||
        fflush(file) || fgetwc(file) != 0xa121 || ftell(file) != 2) return 117;
    if (getwc(file) != 0x8f00ae || ungetwc(0x8faabb, file) != 0x8faabb || ftello(file) != 2 ||
        fseeko(file, 0, SEEK_CUR) || !fgetws(result, 6, file) || memcmp(result, rest, sizeof rest) ||
        fgetwc(file) != WEOF || !feof(file) || ferror(file)) return 118;
    if (ungetwc(WEOF, file) != WEOF || ferror(file)) return 119;
    errno = 0;
    if (ungetwc(0x8fff, file) != WEOF || errno != EILSEQ || !ferror(file)) return 120;
    clearerr(file);
    errno = 0;
    if (fputwc(0x9fff, file) != WEOF || errno != EILSEQ || !ferror(file) || fclose(file)) return 121;

    char truncated[] = {'A', (char)0x8f, (char)0xa2};
    if (!setlocale(LC_CTYPE, "ja_JP.eucJP") || !(file = fmemopen(truncated, sizeof truncated, "rb")) ||
        fgetwc(file) != 'A') return 122;
    errno = 0;
    if (fgetwc(file) != WEOF || errno != EILSEQ || !ferror(file) || !feof(file)) return 123;
    clearerr(file);
    if (fseek(file, 0, SEEK_SET) || fgetwc(file) != 'A' || fclose(file)) return 124;
    if (!setlocale(LC_CTYPE, "zh_CN.eucCN") || !malformed("\x8e\xa1", 2) ||
        !setlocale(LC_CTYPE, "ko_KR.eucKR") || !malformed("\x8f\xa1\x21", 3)) return 125;
    return setlocale(LC_CTYPE, "en_US.UTF-8") ? 0 : 126;
}

static int hexadecimal_printf(void) {
    static const struct {
        const char *format;
        double value;
        const char *expected;
    } cases[] = {
        {"%a", 0.0, "0x0p+0"},
        {"%la", -0.0, "-0x0p+0"},
        {"%#A", -0.0, "-0X0.P+0"},
        {"%A", 0x1.ab4p+42, "0X1.AB4P+42"},
        {"%a", 0x1p-1074, "0x1p-1074"},
        {"%A", -0x1.8p-1073, "-0X1.8P-1073"},
        {"%a", 0x0.fffffffffffffp-1022, "0x1.ffffffffffffep-1023"},
        {"%.1a", 0x1.28p0, "0x1.2p+0"},
        {"%.1a", 0x1.38p0, "0x1.4p+0"},
        {"%.1a", 0x1.2800000000001p0, "0x1.3p+0"},
        {"%.0a", 0x1.fp+2, "0x2p+2"},
        {"%+#012.0A", 1.25, "+0X00001.P+0"},
        {"%-12.2a", 1.5, "0x1.80p+0   "},
        {" %.15a", 1.125, " 0x1.200000000000000p+0"},
        {"%+08a", INFINITY, "    +inf"},
        {"%+08A", -NAN, "     NAN"},
    };
    char text[48];
    const int saved = fegetround();
    if (fesetround(FE_TONEAREST)) return 71;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        const int n = snprintf(text, sizeof text, cases[i].format, cases[i].value);
        if (n != (int)strlen(cases[i].expected) || strcmp(text, cases[i].expected)) return 72 + (int)i;
    }
    if (snprintf(NULL, 0, "%.4a", 1.0) != 11) return 88;
    // Every short buffer gets a terminated prefix and the full required
    // length. Keep a sentinel immediately beyond the caller's capacity.
    const char prefix[] = "0x1.80000000";
    for (size_t capacity = 1; capacity <= sizeof prefix; ++capacity) {
        memset(text, '!', sizeof text);
        if (snprintf(text, capacity, "%.*La", 700, 1.5L) != 707 ||
            strncmp(text, prefix, capacity - 1) || text[capacity - 1] || text[capacity] != '!') return 88;
    }
    if (fesetround(FE_UPWARD) || snprintf(text, sizeof text, "%.1a", 0x1.2000000000001p0) != 8 ||
        strcmp(text, "0x1.3p+0")) return 89;
    wchar_t wide[16];
    if (fesetround(FE_DOWNWARD) || swprintf(wide, 16, L"%.1a", -0x1.21p0) != 9 ||
        wcscmp(wide, L"-0x1.3p+0")) return 90;
    if (fesetround(FE_TOWARDZERO) || snprintf_l(text, sizeof text, LC_GLOBAL_LOCALE, "%.0a", 1.875) != 6 ||
        strcmp(text, "0x1p+0")) return 91;
    return fesetround(saved) ? 92 : 0;
}

int main(void) {
    int variants = stream_variants();
    if (variants) return variants;
    const int conversions = multibyte_conversions();
    if (conversions) return conversions;
    const int euc = euc_conversions();
    if (euc) return euc;
    const int streams = euc_streams();
    if (streams) return streams;
    const int hex = hexadecimal_printf();
    if (hex) return hex;
    if (!setlocale(LC_CTYPE, "en_US.UTF-8") || MB_CUR_MAX < 4) return 1;
    FILE *zero = fopen("/dev/zero", "r");
    if (!zero || fwide(zero, 0) || fgetwc(zero) != 0 || fwide(zero, -1) <= 0 || fclose(zero)) return 2;
    zero = fopen("/dev/zero", "r");
    char bytes[16] = {1};
    if (!zero || !fgets(bytes, 1, zero) || bytes[0] || fwide(zero, 0) >= 0) return 3;
    memset(bytes, 1, sizeof bytes);
    if (fread(bytes, 1, sizeof bytes, zero) != sizeof bytes || fclose(zero)) return 4;
    for (unsigned i = 0; i < sizeof bytes; ++i) if (bytes[i]) return 5;

    wchar_t text[8] = {0, 0, 0, 0, L'!'};
    if (swprintf(text, 4, L"%d", 123456) >= 0 || wcscmp(text, L"123") || text[4] != L'!') return 6;
    if (snprintf(bytes, sizeof bytes, "%.4ls/%lc", L"\u20ac\u20ac", (wint_t)0x1f642) != 8 ||
        strcmp(bytes, "\xe2\x82\xac/\xf0\x9f\x99\x82")) return 7;

    FILE *fp = tmpfile();
    if (!fp || fwide(fp, 0) || fputwc(0x754c, fp) != 0x754c || fwide(fp, 0) <= 0 ||
        fwprintf(fp, L"%lc\n", (wint_t)0x1f642) != 2) return 8;
    rewind(fp);
    if (fgetwc(fp) != 0x754c || !fgetws(text, 8, fp) || wcscmp(text, L"\U0001f642\n")) return 9;
    if (getwc(fp) != WEOF || !feof(fp) || ferror(fp) || ungetwc(0x20ac, fp) != 0x20ac ||
        feof(fp) || getwc(fp) != 0x20ac || fclose(fp)) return 10;

    fp = tmpfile();
    if (!fp) return 11;
    errno = 0;
    if (fputwc(0xd800, fp) != WEOF || errno != EILSEQ || !ferror(fp)) return 12;
    clearerr(fp);
    if (ferror(fp) || fclose(fp)) return 13;
    if (!malformed("\xe2\x82", 2) || !malformed("\xf0\x80\x80\x80", 4) ||
        !malformed("\xed\xa0\x80", 3) || !malformed("\xc2""a", 2)) return 14;

    if (!setlocale(LC_CTYPE, "C") || MB_CUR_MAX != 1) return 15;
    fp = tmpfile();
    if (!fp || fwide(fp, 1) <= 0 || !setlocale(LC_CTYPE, "en_US.UTF-8")) return 16;
    if (fputws(L"\u00ff", fp) < 0 || ftell(fp) != 1) return 17;
    rewind(fp);
    if (fgetwc(fp) != 255 || fgetwc(fp) != WEOF || ferror(fp) || fclose(fp)) return 18;

    int saved = dup(0);
    if (saved < 3 || close(0) || dup(saved) != 0 || close(saved)) return 19;
    float number;
    char tail;
    if (sscanf("3.75x", "%3f%c", &number, &tail) != 2 || number != 3.7f || tail != '5') return 20;
    const int result = memory_streams();
    if (result) return result;
    fp = fopen("/dev/zero", "r");
    if (!fp || fgetwc(fp) != 0 || fwide(fp, 0) <= 0) return 28;
    const int descriptor = fileno(fp);
    if (freopen("/dev/null", "w", fp) != fp || fileno(fp) != descriptor ||
        fwide(fp, 0) || fputs("ok", fp) < 0 || fwide(fp, 0) >= 0 || fclose(fp)) return 29;
    wchar_t pair[3] = {0, 0, L'!'}, word[4] = {0, 0, L'!', L'!'};
    int consumed = -1;
    if (sscanf("\u20ac\U0001f642abX", "%2lc%2ls%n%c", pair, word, &consumed, &tail) != 3 ||
        pair[0] != 0x20ac || pair[1] != 0x1f642 || pair[2] != L'!' ||
        wcscmp(word, L"ab") || word[3] != L'!' || consumed != 9 || tail != 'X') return 30;
    errno = 0;
    if (sscanf("A\xed\xa0\x80", "%lc%lc", pair, pair + 1) != 1 ||
        errno != EILSEQ || pair[0] != L'A' || pair[1] != 0x1f642) return 31;
    if (!setlocale(LC_CTYPE, "C") || sscanf("\xff", "%lc", pair) != 1 || pair[0] != 255) return 32;
    locale_t utf8 = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", NULL);
    if (!utf8 || sscanf_l("\u00e9Z@", utf8, "%2l[A-Z\u00e9]%n%c", word, &consumed, &tail) != 2 ||
        wcscmp(word, L"\u00e9Z") || consumed != 3 || tail != '@') return 33;
    if (sscanf_l("!no", utf8, "%3l[^!]", word) != 0 || wcscmp(word, L"\u00e9Z")) return 34;
    fp = fopen("/dev/null", "w");
    if (!fp || fprintf_l(fp, utf8, "%s%d%n", "Mac", 7, &consumed) != 4 ||
        consumed != 4 || fclose(fp)) return 35;
    freelocale(utf8);
    errno = EBUSY;
    if (ELAST != ENOTCAPABLE || sys_nerr != ELAST + 1 ||
        strcmp(strerror(ENOTCAPABLE), "Capabilities insufficient") || errno != EBUSY) return 36;
    const char *denied = strerror(EPERM);
    if (strcmp(strerror(sys_nerr), "Unknown error: 108") || errno != EINVAL ||
        strcmp(denied, "Operation not permitted") || strcmp(sys_errlist[ENOTCAPABLE], "Capabilities insufficient")) return 37;
    char truncated[7] = "!!!!!!";
    errno = EBUSY;
    if (strerror_r(ENOTCAPABLE, truncated, 5) != ERANGE || strcmp(truncated, "Capa") ||
        truncated[5] != '!' || errno != EBUSY) return 38;
    puts("SDK wide stdio passed");
    return 0;
}
