#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(struct itimerval) == 32, "Darwin LP64 itimerval");

static int fork_timers(void) {
    struct itimerval arm = {{17, 1000}, {60, 0}}, off = {0}, previous;
    for (int kind = ITIMER_REAL; kind <= ITIMER_PROF; ++kind)
        if (setitimer(kind, &arm, NULL)) return 1;
    pid_t pid = fork();
    if (!pid) {
        for (int kind = ITIMER_REAL; kind <= ITIMER_PROF; ++kind) {
            if (getitimer(kind, &previous) || previous.it_value.tv_sec || previous.it_value.tv_usec ||
                previous.it_interval.tv_sec || previous.it_interval.tv_usec) _exit(10 + kind);
        }
        _exit(0);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) return 2;
    for (int kind = ITIMER_REAL; kind <= ITIMER_PROF; ++kind)
        if (setitimer(kind, &off, &previous) || previous.it_value.tv_sec <= 0 ||
            previous.it_interval.tv_sec != 17 || previous.it_interval.tv_usec != 1000) return 3;
    return 0;
}

static int cpu_signals(void) {
    sigset_t mask, old_mask;
    if (sigemptyset(&mask) || sigaddset(&mask, SIGVTALRM) || sigaddset(&mask, SIGPROF) ||
        sigprocmask(SIG_BLOCK, &mask, &old_mask)) return 4;
    struct itimerval arm = {{0, 0}, {0, 10000}}, remaining;
    if (setitimer(ITIMER_VIRTUAL, &arm, NULL) || setitimer(ITIMER_PROF, &arm, NULL)) return 5;

    // Generate user CPU time. A wall clock bounds the wait even if a signal
    // is missing. Both one-shot signals must be pending before unblocking.
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 5000000000ULL;
    volatile unsigned work = 1;
    for (;;) {
        sigset_t pending;
        if (sigpending(&pending)) return 6;
        if (sigismember(&pending, SIGVTALRM) == 1 && sigismember(&pending, SIGPROF) == 1) break;
        if (clock_gettime_nsec_np(CLOCK_MONOTONIC) >= deadline) return 7;
        for (unsigned i = 0; i < 8192; ++i) work = work * 33U + i;
    }
    int first, second;
    if (sigwait(&mask, &first) || sigwait(&mask, &second) || first == second ||
        !sigismember(&mask, first) || !sigismember(&mask, second)) return 8;
    for (int kind = ITIMER_VIRTUAL; kind <= ITIMER_PROF; ++kind)
        if (getitimer(kind, &remaining) || remaining.it_value.tv_sec || remaining.it_value.tv_usec) return 9;
    return sigprocmask(SIG_SETMASK, &old_mask, NULL) ? 10 : 0;
}

int main(void) {
    int result = fork_timers();
    if (result) return result;
    result = cpu_signals();
    if (result) return result;
    struct itimerval invalid = {{0, 0}, {0, 1000000}};
    if (setitimer(ITIMER_PROF, &invalid, NULL) != -1 || errno != EINVAL) return 11;
    puts("SDK interval timers passed");
    return 0;
}
