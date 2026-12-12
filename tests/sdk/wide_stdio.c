#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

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

int main(void) {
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
    puts("SDK wide stdio passed");
    return 0;
}
