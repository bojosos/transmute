#include <errno.h>
#include <limits.h>
#include <nl_types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(NL_SETD == 1 && NL_SETMAX == 255 && NL_MSGMAX == 32767 && NL_TEXTMAX == 2048,
               "Darwin catalog limits");

static int save(const char *name, const void *data, size_t size) {
    FILE *f = fopen(name, "wb");
    if (!f) return 0;
    const size_t written = fwrite(data, 1, size, f);
    return !fclose(f) && written == size;
}

static int malformed(const unsigned char *data, size_t size) {
    if (!save("bad.cat", data, size)) return 0;
    errno = 0;
    return catopen("./bad.cat", 0) == (nl_catd)-1 && errno == EFTYPE;
}

static int binary_catalog(void) {
    // Darwin v1, one set at byte 32. Put the message table *before*
    // the strings to exercise offsets independently of gencat's layout.
    unsigned char binary[91] = {
        '*', 'n', 'a', 'z', 'g', 'u', 'l', '*',
        [11] = 1, [23] = 1, [31] = 32,
        [35] = 3, [51] = 72, [59] = 88, [63] = 3, [67] = 1,
        [75] = 7, [88] = 'o', [89] = 'k'
    };
    if (!save("zz_XY.UTF-8.demo", binary, sizeof binary) || setenv("LANG", "zz_XY.UTF-8@variant", 1) ||
        setenv("NLSPATH", "./unknown/%N:./%l_%t.%c.%N", 1)) return 1;
    nl_catd cat = catopen("demo", 0);
    if (cat == (nl_catd)-1 || strcmp(catgets(cat, 3, 7, ""), "ok") || catclose(cat)) return 2;
    if (!malformed(binary, 31)) return 3;
    binary[83] = 3;  // message starts past the end of the string area
    if (!malformed(binary, sizeof binary)) return 4;
    binary[83] = 0;
    binary[90] = 'x';  // no terminating NUL
    if (!malformed(binary, sizeof binary)) return 5;
    binary[90] = 0;
    binary[23] = 2;
    binary[43] = 32;  // circular set chain
    if (!malformed(binary, sizeof binary)) return 6;
    return 0;
}

static int inherited(nl_catd cat, const char *saved) {
    const pid_t child = fork();
    if (child < 0) return 20;
    if (!child) {
        if (strcmp(saved, "original") || catgets(cat, 3, 9, "") != saved) _exit(21);
        if (strcmp(catgets(cat, 11, 45, ""), "also present")) _exit(22);
        if (catclose(cat) || catclose(cat) != -1 || errno != EBADF) _exit(23);
        _exit(0);
    }
    int status = -1;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "catalog child status=%d\n", status);
        return 24;
    }
    if (catgets(cat, 3, 9, "") != saved || strcmp(saved, "original") || catclose(cat)) return 25;
    return 0;
}

static int compile_catalog(void) {
    static const char input[] = "$ translator comment\n$set 3\n9 original\n17 retained\n18 remove\n"
                                "$set 11\n45 also present\n";
    static const char patch[] = "$delset 11\n$set 3\n18\n$quote \"\n9 \"new\\n\\101\\\nB\"\n23 \"\"\n";
    static const char bad[] = "$set 3\n9 damaged\n$unknown\n";
    if (!save("source", input, sizeof input - 1) || !save("patch", patch, sizeof patch - 1) ||
        !save("bad", bad, sizeof bad - 1) || system("gencat messages.cat source")) return 7;
    unsigned char header[32];
    FILE *file = fopen("messages.cat", "rb");
    if (!file || fread(header, 1, sizeof header, file) != sizeof header || fclose(file) ||
        memcmp(header, "*nazgul*", 8) || header[11] != 1 || header[23] != 2 || header[31] != 32) return 8;
    nl_catd original = catopen("./messages.cat", 0);
    if (original == (nl_catd)-1) return 9;
    const char *saved = catgets(original, 3, 9, "");
    if (strcmp(saved, "original")) return 10;
    char fallback[] = "no translation";
    errno = ERANGE;
    if (catgets(original, 3, 404, fallback) != fallback || catgets(original, 99, 9, fallback) != fallback ||
        catgets((nl_catd)-1, 1, 1, fallback) != fallback || errno != ERANGE) return 11;
    if (system("/usr/bin/gencat messages.cat - < patch")) return 12;
    const int rejected = system("gencat messages.cat bad 2>/dev/null");
    if (rejected == -1 || !WIFEXITED(rejected) || !WEXITSTATUS(rejected)) return 13;
    if (setenv("NLSPATH", "./%N.cat", 1)) return 14;
    nl_catd edited = catopen("messages", NL_CAT_LOCALE);
    if (edited == (nl_catd)-1 || strcmp(catgets(edited, 3, 9, fallback), "new\nAB") ||
        strcmp(catgets(edited, 3, 17, fallback), "retained") || *catgets(edited, 3, 23, fallback) ||
        catgets(edited, 3, 18, fallback) != fallback || catgets(edited, 11, 45, fallback) != fallback ||
        catclose(edited)) return 15;
    if (unlink("messages.cat") || catopen("./messages.cat", 0) != (nl_catd)-1 || errno != ENOENT) return 16;
    return inherited(original, saved);
}

int main(void) {
    char root[] = "/tmp/alchemy-catalog-XXXXXX";
    if (!mkdtemp(root) || chdir(root)) return 30;
    int result = binary_catalog();
    if (!result) result = compile_catalog();
    if (result) fprintf(stderr, "catalog step=%d errno=%d\n", result, errno);
    unlink("zz_XY.UTF-8.demo");
    unlink("bad.cat");
    unlink("messages.cat");
    unlink("source");
    unlink("patch");
    unlink("bad");
    if (chdir("/") || rmdir(root)) return result ? result : 31;
    if (!result) puts("SDK message catalogs passed");
    return result;
}
