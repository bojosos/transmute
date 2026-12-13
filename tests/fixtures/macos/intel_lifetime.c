/* Exercise compiler runtime entry points without a host C++ runtime. */
int puts(const char *);
char *getenv(const char *);
int atexit(void (*)(void));
void exit(int);
void _exit(int);
int __cxa_guard_acquire(unsigned long *);
void __cxa_guard_abort(unsigned long *);
void __cxa_guard_release(unsigned long *);
int __cxa_atexit(void (*)(void *), void *, void *);
void _tlv_atexit(void (*)(void *), void *);
void *_tlv_bootstrap(void *);

static unsigned long guard;
/* Force stricter alignment than the interpreter's usual 4 KiB mapping. */
static __thread int phase __attribute__((aligned(8192))) = 1;

static void report(void *text) {
    puts((const char *)text);
}

static void last(void) {
    if (phase != 3) _exit(14);
    puts("added");
}

static void register_another(void) {
    ++phase;
    atexit(last);
    puts("adding");
}

static void stop(void *unused) {
    (void)unused;
    puts("stopping");
    _exit(17);
}

static void repeat(void *argument) {
    _tlv_atexit(repeat, argument);
}

__attribute__((constructor)) static void start(void) {
    __cxa_atexit(report, "global", 0);
    _tlv_atexit(report, "thread");
    if (getenv("EARLY")) exit(6);
    ++phase;
}

int main(int argc, char **argv) {
    const volatile unsigned long address = (unsigned long)&phase;
    if (address & 8191) return 15;
    if (argc > 1) {
        switch (*argv[1]) {
        case 'u': __cxa_guard_release(&guard); break;
        case 'r': __cxa_guard_acquire(&guard); __cxa_guard_acquire(&guard); break;
        case 'f': _tlv_bootstrap(&guard); break;
        case 'd': atexit((void (*)(void))&guard); break;
        case 'm': __cxa_guard_acquire((unsigned long *)((char *)&guard + 1)); break;
        case 'e': exit(7); break;
        case 'i': _exit(8); break;
        case 's': _tlv_atexit(stop, 0); break;
        case 'b': _tlv_atexit(repeat, 0); break;
        case 'k':
            __asm__ volatile ("syscall" : : "a"(0x02000001), "D"(9) : "rcx", "r11", "memory");
            __builtin_unreachable();
        }
        return 10;
    }
    if (!__cxa_guard_acquire(&guard)) return 11;
    __cxa_guard_abort(&guard);
    if (!__cxa_guard_acquire(&guard)) return 12;
    __cxa_guard_release(&guard);
    if (__cxa_guard_acquire(&guard) || *(unsigned char *)&guard != 1) return 13;
    _tlv_atexit(report, "thread 2");
    return atexit(register_another);
}
