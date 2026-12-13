extern int printf(const char *, ...);
extern unsigned long strlen(const char *);
extern unsigned long strnlen(const char *, unsigned long);
extern char *strchr(const char *, int);
extern int strcmp(const char *, const char *);
extern int strncmp(const char *, const char *, unsigned long);
extern int memcmp(const void *, const void *, unsigned long);
extern void *memset(void *, int, unsigned long);
extern void *memmove(void *, const void *, unsigned long);
extern void *memcpy(void *, const void *, unsigned long);
extern void exit(int);
extern void *malloc(unsigned long);
extern void *calloc(unsigned long, unsigned long);
extern void *realloc(void *, unsigned long);
extern void free(void *);
extern int *__error(void);
extern char *getenv(const char *);
extern unsigned long strtoul(const char *, char **, int);
extern void __bzero(void *, unsigned long);
extern void arc4random_buf(void *, unsigned long);
extern void *__stdoutp;
extern int fprintf(void *, const char *, ...);
extern int fputs(const char *, void *);
extern unsigned long fwrite(const void *, unsigned long, unsigned long, void *);
extern void *dlopen(const char *, int);
extern char *dlerror(void);

static volatile int initialized;
static volatile long divisor = -37;
static volatile unsigned long factor = 13;
static volatile float denominator = 4.0f;

__attribute__((constructor)) static void initialize(void) {
    initialized = 1;
}

int main(int argc, char **argv, char **envp) {
    if (!initialized) return 90;
    if (argc == 2) {
        if (!strcmp(argv[1], "limited")) {
            unsigned char *p = malloc(16);
            if (!p) return 98;
            p[0] = 23;
            if (malloc(1) || realloc(p, 17) || *__error() != 12 || p[0] != 23) return 99;
            free(p);
            p = malloc(16);
            if (!p) return 100;
            free(p);
            return 0;
        }
        const char *input = getenv("ALCHEMY_INTEGER");
        char *end = 0;
        if (!input || strtoul(input, &end, 0) != 0xface || !end || *end != '!' || getenv("NOT_SET")) return 101;
        if (strtoul("18446744073709551616", &end, 10) != ~0UL || *end || *__error() != 34) return 102;
        if (strtoul("-1", 0, 10) != ~0UL || strtoul("077", 0, 0) != 63) return 103;
        unsigned char *p = calloc(4, 8);
        if (!p || ((unsigned long)p & 15) || p[0] || p[31]) return 104;
        arc4random_buf(p, 32);
        __bzero(p, 32);
        p[7] = 42;
        p = realloc(p, 64);
        if (!p || p[7] != 42 || p[31]) return 105;
        if (realloc(p, ~0UL) || *__error() != 12 || p[7] != 42 || calloc(~0UL, 2)) return 106;
        if (fprintf(__stdoutp, "value %u ", (unsigned)p[7]) != 9 || fputs("ok", __stdoutp) < 0 ||
            fwrite("!\n", 1, 2, __stdoutp) != 2) return 107;
        free(p);
        free(0);
        if (dlerror() || dlopen("/usr/lib/not-loaded.dylib", 2) || !dlerror() || dlerror()) return 108;
        if (!envp[0] || !envp[1] || envp[2]) return 109;
        envp[2] = "NOT_SET=past-end";
        if (getenv("NOT_SET")) return 110;
        return 0;
    }
    const long n = -5000000000L;
    if (n / divisor != 135135135 || n % divisor != -5) return 94;
    const unsigned long x = 0xf000000000000001UL;
    const unsigned __int128 product = (unsigned __int128)x * factor;
    if ((unsigned long)(product >> 64) != 12 || (unsigned long)product != 0x300000000000000dUL) return 95;
    if (x % factor != 0xf000000000000001UL % 13) return 96;
    const float ratio = (float)divisor / denominator;
    if (ratio != -9.25f || (double)(ratio + 0.25f) != -9.0) return 97;
    char buffer[16];
    if (memset(buffer, 0, sizeof buffer) != buffer || memcpy(buffer, argv[0], 5) != buffer ||
        memmove(buffer + 1, buffer, 5) != buffer + 1 || memcmp(buffer, "//test", 7)) return 91;
    if (strcmp(buffer + 1, argv[0]) || strncmp(buffer + 2, "text", 2) ||
        strnlen(buffer, 3) != 3 || strchr(buffer, 's') != buffer + 4) return 92;
    if (argc > 1) {
        printf("%zu %ld %llx %u %c %X %lld\n", strlen(buffer), -5000000000L, 0x123456789ULL,
               4294967295U, 'A', 0xfeedU, -9223372036854775807LL - 1);
        exit(37);
        return 93;
    }
    // Five integer varargs fit in RSI through R9. The rest are on the stack.
    return printf("%d %d %d %d %d %d %s\n", argc, -2, 3, 4, 5, 6, argv[0]);
}
