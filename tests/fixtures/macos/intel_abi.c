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

static volatile int initialized;

__attribute__((constructor)) static void initialize(void) {
    initialized = 1;
}

int main(int argc, char **argv) {
    if (!initialized) return 90;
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
