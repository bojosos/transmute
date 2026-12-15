#include <signal.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t calls, depth, peak, error, target;
static unsigned char fault_stack[MINSIGSTKSZ];

_Static_assert(offsetof(ucontext_t, uc_mcontext) == 48, "Darwin signal context");
_Static_assert(sizeof(struct __darwin_mcontext64) == 816, "Darwin ARM64 register state");

static void inspect_context(int sig, siginfo_t *info, void *saved) {
    const ucontext_t *uc = saved;
    ++calls;
    if (sig != SIGUSR2 || !info || info->si_signo != sig || !uc ||
        uc->uc_mcsize != sizeof(*uc->uc_mcontext) || !uc->uc_mcontext ||
        !uc->uc_mcontext->__ss.__sp || !uc->uc_mcontext->__ss.__pc ||
        !sigismember(&uc->uc_sigmask, SIGUSR1) || sigismember(&uc->uc_sigmask, SIGUSR2))
        error = 1;
}

static void handle(int sig) {
    ++depth;
    if (depth > peak) peak = depth;
    if (++calls == 1 && target && raise(target)) error = 1;
    if (sig != SIGUSR1 && sig != SIGUSR2) error = 1;
    --depth;
}

static int check_delivery(int flags, int blocked, int nested, int expected_depth) {
    struct sigaction action = {0};
    action.sa_handler = handle;
    action.sa_flags = flags;
    if (blocked && sigaddset(&action.sa_mask, blocked)) return 0;
    if (sigaction(SIGUSR1, &action, NULL) || sigaction(SIGUSR2, &action, NULL)) return 0;
    calls = depth = peak = error = 0;
    target = nested;
    return !raise(SIGUSR1) && calls == 2 && peak == expected_depth && !depth && !error;
}

static void stack_fault(int sig, siginfo_t *info, void *saved) {
    ucontext_t *uc = saved;
    mcontext_t mc = uc->uc_mcontext;
    if (sig != SIGSEGV || info->si_signo != sig || info->si_code != 1 ||
        (uintptr_t)info->si_addr != mc->__es.__far || mc->__es.__far >= mc->__ss.__sp ||
        mc->__ss.__x[9] != (1ULL << 32) || !uc->uc_onstack) _exit(17);
    stack_t disable = {.ss_flags = SS_DISABLE};
    stack_t current;
    if (sigaltstack(NULL, &current) || current.ss_flags != SS_ONSTACK || current.ss_sp != fault_stack)
        _exit(22);
    if (sigaltstack(&disable, NULL) != -1 || errno != EINVAL) _exit(20);
    stack_t install = {.ss_sp = fault_stack, .ss_size = sizeof fault_stack};
    if (sigaltstack(&install, NULL) != -1 || errno != EPERM) _exit(21);
    ++calls;
    mc->__ss.__pc = mc->__ss.__lr;  // Skip the failed probe on sigreturn.
}

static int check_stack_probe(void) {
    stack_t alternate = {.ss_sp = fault_stack, .ss_size = sizeof fault_stack};
    struct sigaction action = {0};
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    action.sa_sigaction = stack_fault;
    if (sigaltstack(&alternate, NULL) || sigaction(SIGSEGV, &action, NULL)) return 0;
    calls = 0;
    // The size is passed in X9. No probe changes SP or reserves a frame.
    __asm__ volatile ("mov x9, #256\nbl ___chkstk_darwin" ::: "x9", "x30", "memory");
    __asm__ volatile ("mov x9, #256\nbl ____chkstk_darwin" ::: "x9", "x30", "memory");
    __asm__ volatile ("mov x9, #0x100000000\nbl _thread_chkstk_darwin" ::: "x9", "x30", "memory");
    stack_t disable = {.ss_flags = SS_DISABLE};
    return calls == 1 && !sigaltstack(&disable, NULL) && !sigaltstack(NULL, &alternate) &&
        alternate.ss_flags == SS_DISABLE && alternate.ss_sp == fault_stack && alternate.ss_size == sizeof fault_stack;
}

static volatile uintptr_t fault_address;

static void mapping_fault(int sig, siginfo_t *info, void *saved) {
    mcontext_t mc = ((ucontext_t *)saved)->uc_mcontext;
    if (sig != target || info->si_signo != sig || info->si_code != 1 ||
        (uintptr_t)info->si_addr != fault_address || mc->__es.__far != fault_address) _exit(18);
    ++calls;
    mc->__ss.__pc += 4;  // Resume past the single ARM64 probe below.
}

static int check_mapping_faults(void) {
    struct sigaction action = {0};
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = mapping_fault;
    if (sigaction(SIGBUS, &action, NULL) || sigaction(SIGSEGV, &action, NULL)) return 0;
    const size_t page = (size_t)getpagesize();
    char name[] = "/tmp/alchemy-signal-XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || unlink(name) || ftruncate(fd, 2 * page)) return 0;
    void *view = mmap(NULL, page + 1, PROT_READ, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED || close(fd)) return 0;
    fault_address = (uintptr_t)view + page + 2;
    calls = 0;
    target = SIGBUS;
    __asm__ volatile ("strb wzr, [%0]" :: "r"(fault_address) : "memory");
    if (calls != 1 || munmap(view, page + 1)) return 0;
    target = SIGSEGV;
    __asm__ volatile ("ldrb w9, [%0]" :: "r"(fault_address) : "x9", "memory");
    return calls == 2;
}

int main(void) {
    if (!check_delivery(0, 0, SIGUSR1, 1)) return 1;
    if (!check_delivery(SA_NODEFER, 0, SIGUSR1, 2)) return 2;
    if (!check_delivery(SA_NODEFER, SIGUSR1, SIGUSR1, 1)) return 3;
    if (!check_delivery(0, SIGUSR2, SIGUSR2, 1)) return 4;

    sigset_t set = 0, pending, current;
    calls = target = 0;
    if (sigaddset(&set, SIGUSR1) || sigprocmask(SIG_BLOCK, &set, NULL) ||
        kill(getpid(), SIGUSR1) || calls) return 5;
    struct sigaction action = {0};
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = inspect_context;
    if (sigaction(SIGUSR2, &action, NULL) || raise(SIGUSR2) || calls != 1 || error) return 15;
    calls = 0;
    volatile int *heap = malloc(sizeof(int));
    if (!heap) return 6;
    *heap = 42;
    volatile int local = 17;
    const pid_t parent = getpid();
    int status = 0;
    pid_t pid = fork();
    if (pid == 0) {
        if (getpid() == parent || getppid() != parent || sigpending(&pending) || pending ||
            sigprocmask(SIG_SETMASK, NULL, &current) || !sigismember(&current, SIGUSR1)) _exit(10);
        if (raise(SIGUSR1) || calls || sigpending(&pending) || !sigismember(&pending, SIGUSR1)) _exit(11);
        if (signal(SIGUSR1, SIG_IGN) == SIG_ERR || sigpending(&pending) || pending) _exit(12);
        *heap = local = calls = 99;
        _exit(37);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 37) return 7;
    if (calls || local != 17 || *heap != 42) return 8;
    free((void *)heap);
    if (sigpending(&pending) || !sigismember(&pending, SIGUSR1) ||
        sigprocmask(SIG_UNBLOCK, &set, NULL) || calls != 1) return 9;
    pid = fork();
    if (pid == 0) {
        kill(getpid(), SIGTERM);
        _exit(13);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) return 14;
    if (!check_stack_probe()) return 16;
    if (!check_mapping_faults()) return 19;
    puts("SDK signals passed");
    return 0;
}
