// A freestanding Darwin C++ word counter. Each argument is one input line.
// The compiler emits the guard for the per-process accumulator, the TLS
// descriptors for the per-thread state, and the destructor registrations.
extern "C" {
int printf(const char *, ...);
int atexit(void (*)(void));
}

struct Counter {
    const char *name;
    unsigned value;
    explicit Counter(const char *label) : name(label), value(0) {}
    ~Counter() { printf("%s %u\n", name, value); }
};

static Counter bytes("bytes");
static thread_local Counter words("words");
alignas(64) thread_local unsigned frequency[26];
thread_local unsigned lineNumber = 1;
static thread_local const char *volatile letterName = "a";

static Counter& lines() {
    static Counter count("lines");
    return count;
}

static void report() {
    printf("%s %u\n", letterName, frequency[0]);
}

static void consume(const char *input) {
    ++lines().value;
    bool inside = false;
    while (*input) {
        const unsigned char ch = *input++;
        const unsigned letter = (ch | 32U) - 'a';
        if (letter < 26) ++frequency[letter];
        const bool separator = ch == ' ' || ch == '\t';
        if (!inside && !separator) ++words.value;
        inside = !separator;
        ++bytes.value;
    }
    ++lineNumber;
}

extern "C" int main(int argc, char **argv) {
    if (argc == 1) return 1;
    const volatile unsigned long address = (unsigned long)frequency;
    if (lineNumber != 1 || frequency[0] || (address & 63)) return 2;
    for (int i = 1; i < argc; ++i) consume(argv[i]);
    if (lineNumber != (unsigned)argc || lines().value + 1 != lineNumber) return 3;
    return atexit(report) ? 4 : 0;
}
