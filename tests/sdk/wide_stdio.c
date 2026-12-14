#define _DARWIN_UNLIMITED_STREAMS 1
#include <dlfcn.h>
#include <errno.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>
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

int main(void) {
    int variants = stream_variants();
    if (variants) return variants;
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
