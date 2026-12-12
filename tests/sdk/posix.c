#include <errno.h>
#include <spawn.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(sizeof(posix_spawnattr_t) == 8 && sizeof(posix_spawn_file_actions_t) == 8, "spawn handles");
_Static_assert(sizeof(struct rlimit) == 16 && sizeof(struct rusage) == 144, "resource ABI");
_Static_assert(offsetof(struct rusage, ru_stime) == 16 && sizeof(siginfo_t) == 104, "wait ABI");

int main(void) {
    long page = sysconf(_SC_PAGESIZE);
    if (page != 16384 || getpagesize() != page) return 1;
    void *mapping = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    volatile unsigned char *p = mapping;
    if (mapping == MAP_FAILED || p[page - 1] != 0) return 2;
    p[page - 1] = 42;
    char residency;
    if (mprotect(mapping, page, PROT_READ) || p[page - 1] != 42) return 3;
    if (mincore(mapping, page, &residency) || !(residency & MINCORE_INCORE) ||
        munmap(mapping, page)) return 4;

    struct rlimit files;
    if (getrlimit(RLIMIT_NOFILE, &files) || !files.rlim_cur || files.rlim_cur > files.rlim_max) return 5;
    int channel[2];
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (pipe(channel) || posix_spawn_file_actions_init(&actions) || posix_spawnattr_init(&attr)) return 6;
    if (posix_spawn_file_actions_addclose(&actions, channel[0]) ||
        posix_spawn_file_actions_adddup2(&actions, channel[1], STDOUT_FILENO) ||
        posix_spawn_file_actions_addclose(&actions, channel[1])) return 7;
    short flags;
    if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP) ||
        posix_spawnattr_getflags(&attr, &flags) || flags != POSIX_SPAWN_SETPGROUP) return 8;
    char *args[] = {"sh", "-c", "echo child; exit 23", NULL};
    pid_t pid;
    if (posix_spawn(&pid, "/bin/sh", &actions, &attr, args, environ)) return 9;
    if (posix_spawnattr_destroy(&attr) || posix_spawn_file_actions_destroy(&actions) ||
        close(channel[1])) return 10;

    siginfo_t info;
    if (waitid(P_PID, pid, &info, WEXITED | WNOWAIT) ||
        info.si_pid != pid || info.si_signo != SIGCHLD ||
        info.si_code != CLD_EXITED || info.si_status != 23) return 11;
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WIFSIGNALED(status) || WEXITSTATUS(status) != 23) return 12;
    if (waitpid(pid, &status, WNOHANG) != -1 || errno != ECHILD) return 13;
    const char expected[] = "child\n";
    char output[sizeof expected];
    size_t used = 0;
    while (used < sizeof output) {
        ssize_t count = read(channel[0], output + used, sizeof output - used);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return 14;
        if (!count) break;
        used += (size_t)count;
    }
    if (used != sizeof expected - 1 || memcmp(output, expected, used) || close(channel[0])) return 14;
    struct rusage usage;
    if (getrusage(RUSAGE_CHILDREN, &usage) || usage.ru_utime.tv_usec < 0 ||
        usage.ru_utime.tv_usec >= 1000000) return 15;
    puts("SDK POSIX passed");
    return 0;
}
