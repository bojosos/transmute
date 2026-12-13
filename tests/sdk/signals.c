#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t calls, depth, peak, error, target;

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
    puts("SDK signals passed");
    return 0;
}
