#include <errno.h>
#include <fenv.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile unsigned trace;
static int process_mode, registered, failed, handshake, stop_child, forbidden;
static int channel[2];

static void record(unsigned digit) { trace = trace * 10 + digit; }
static void prepare_late(void) { record(3); }
static void parent_late(void) { record(6); }
static void child_late(void) { record(9); }

static void prepare_first(void) { record(1); errno = EDOM; }
static void prepare_second(void) {
    record(2);
    if (!registered) {
        registered = 1;
        if (pthread_atfork(prepare_late, parent_late, child_late)) failed = 1;
    }
}

static void parent_first(void) {
    record(4);
    if (handshake) {
        if (write(channel[1], "P", 1) != 1) failed = 1;
        close(channel[1]);
    }
}
static void parent_second(void) { record(5); errno = EDOM; }

static void child_first(void) {
    record(7);
    if (stop_child) _exit(23);
    if (forbidden) {
        // A worker's child hooks are subject to the same guard as its caller.
        (void)pthread_atfork(NULL, NULL, NULL);
        _exit(24);
    }
    if (handshake) {
        char reply;
        close(channel[1]);
        if (read(channel[0], &reply, 1) != 1 || reply != 'P') _exit(25);
        close(channel[0]);
    }
    if (process_mode && (fegetround() != FE_DOWNWARD || !(fetestexcept(FE_INEXACT)))) _exit(26);
}
static void child_second(void) { record(8); errno = EDOM; }

static int reaped(pid_t pid, int expected) {
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == expected;
}

static int repeat_fork(void) {
    trace = 0;
    errno = ERANGE;
    const pid_t pid = fork();
    if (!pid) _exit(trace == 321789 && errno == ERANGE ? 0 : 27);
    return trace == 321456 && errno == ERANGE && reaped(pid, 0);
}

static int refused(int expected) {
    trace = 0;
    errno = 0;
    const pid_t pid = fork();
    if (!pid) _exit(28);
    return pid == -1 && errno == expected && trace == 321456;
}

static int compare(const void *a, const void *b) {
    // The host's sort continuation cannot be resumed by a process fork.
    if (!refused(ENOTSUP)) failed = 1;
    return *(const int *)a - *(const int *)b;
}

int main(void) {
    const char *mode = getenv("ALCHEMY_FORK_MODE");
    if (!mode || (strcmp(mode, "process") && strcmp(mode, "worker"))) return 1;
    process_mode = !strcmp(mode, "process");
    if (pthread_atfork(prepare_first, parent_first, child_first) ||
        pthread_atfork(prepare_second, parent_second, child_second)) return 2;
    if (process_mode) {
        if (pipe(channel) || fesetround(FE_DOWNWARD) || feraiseexcept(FE_INEXACT)) return 3;
        handshake = 1;
    }
    errno = ERANGE;
    const pid_t pid = fork();
    handshake = 0;
    if (!pid) {
        if (errno != ERANGE || failed || !registered || trace != 2178) _exit(29);
        // The child's own next fork must include the prepare-time registration.
        if (process_mode && !repeat_fork()) _exit(30);
        _exit(0);
    }
    if (errno != ERANGE || failed || !registered || trace != 2145 || !reaped(pid, 0)) return 4;
    if (process_mode) close(channel[0]);
    if (!repeat_fork()) return 5;

    trace = 0;
    const pid_t borrowed = vfork();
    if (!borrowed) _exit(trace ? 31 : 0);
    if (trace || !reaped(borrowed, 0)) return 6;

    stop_child = 1;
    trace = 0;
    const pid_t stopped = fork();
    if (!stopped) _exit(32);
    if (trace != 321456 || !reaped(stopped, 23)) return 7;
    stop_child = 0;
    if (process_mode) {
        int pair[2] = {2, 1};
        trace = 0;
        qsort(pair, 2, sizeof *pair, compare);
        if (failed || trace != 321456 || pair[0] != 1 || pair[1] != 2) return 8;
    } else {
        void *mapping = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mapping == MAP_FAILED || !refused(ENOTSUP) || munmap(mapping, 16384)) return 9;
        forbidden = 1;
        if (!refused(ENOSYS)) return 10;
    }
    puts("SDK pthread_atfork passed");
    return 0;
}
