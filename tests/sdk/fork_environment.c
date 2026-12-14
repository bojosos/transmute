#include <crt_externs.h>
#include <errno.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int matches(const char *value) {
    const char *actual = getenv("SDK_FORK_ENV");
    return actual && !strcmp(actual, value);
}

static int reaped_as(pid_t pid, int expected) {
    int status;
    if (pid <= 0 || waitpid(pid, &status, 0) != pid) return 0;
    if (WIFEXITED(status) && WEXITSTATUS(status) == expected) return 1;
    fprintf(stderr, "fork environment child wait status %#x\n", status);
    return 0;
}

static int reaped(pid_t pid) { return reaped_as(pid, 0); }

static int pipe_equals(int fd, const char *expected) {
    char data[48];
    size_t used = 0;
    while (used < sizeof data) {
        ssize_t got = read(fd, data + used, sizeof data - used);
        if (got < 0) return 0;
        if (!got) break;
        used += (size_t)got;
    }
    return !close(fd) && used == strlen(expected) && !memcmp(data, expected, used);
}

// Both fork modes must give the child its own copy of any pending output.
// The raw exit discards only the child's trailing partial line.
static int fork_stdio(void) {
    int p[2], saved = dup(1);
    if (saved < 0 || pipe(p) || dup2(p[1], 1) != 1 || close(p[1])) return 0;
    if (setvbuf(stdout, NULL, _IOLBF, 0) || fputs("held-", stdout) < 0) return 0;
    pid_t pid = fork();
    if (!pid) {
        if (fputs("child\n", stdout) < 0 || fputs("discard", stdout) < 0) _exit(26);
        _exit(0);
    }
    if (!reaped(pid) || fputs("parent\n", stdout) < 0 || setvbuf(stdout, NULL, _IONBF, 0) ||
        dup2(saved, 1) != 1 || close(saved)) return 0;
    return pipe_equals(p[0], "held-child\nheld-parent\n");
}

// Prime the generator before fork. The marker also rules out a false pass
// if the child got a private copy of the zero-filled anonymous mapping.
static int fork_random(void) {
    struct page {
        unsigned char child[32];
        volatile int written;
    } *shared = mmap(NULL, sizeof *shared, PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (shared == MAP_FAILED) return 0;
    unsigned char parent[32];
    arc4random_buf(parent, sizeof parent);
    pid_t pid = fork();
    if (!pid) {
        arc4random_buf(shared->child, sizeof shared->child);
        shared->written = 1;
        exit(0);
    }
    arc4random_buf(parent, sizeof parent);
    int ok = reaped(pid) && shared->written && memcmp(parent, shared->child, sizeof parent);
    return !munmap(shared, sizeof *shared) && ok;
}

static void quick_c(void) { if (write(1, "c", 1) != 1) _Exit(1); }
static void quick_b(void) { if (write(1, "b", 1) != 1) _Exit(1); }
static void quick_a(void) {
    // A handler may register another one, but dispatch already took its list.
    if (at_quick_exit(quick_c) || write(1, "a", 1) != 1) _Exit(1);
}

static int fork_quick_exit(int add_handler) {
    int p[2];
    if (pipe(p)) return 0;
    pid_t pid = fork();
    if (!pid) {
        if (dup2(p[1], 1) != 1 || close(p[1]) || close(p[0])) _Exit(1);
        if (setvbuf(stdout, NULL, _IOLBF, 0) || printf("hello, ") != 7 || fflush(stdout) ||
            printf("world") != 5 || (add_handler && at_quick_exit(quick_a))) _Exit(1);
        quick_exit(37);
    }
    if (close(p[1]) || !reaped_as(pid, 37)) return 0;
    return pipe_equals(p[0], add_handler ? "hello, abc" : "hello, bc");
}

int main(int argc, char **argv) {
    uint32_t magic;
    struct mach_header_64 *header = _NSGetMachExecuteHeader();
    if (!header) return 10;
    memcpy(&magic, header, sizeof magic);
    if (*_NSGetArgc() != argc || *_NSGetArgv() != argv || magic != 0xfeedfacf) return 10;
    char **name = _NSGetProgname();
    const char *initial = getprogname();
    if (!name || !initial || *name != initial) return 13;
    setprogname("/tmp/sdk-program");
    if (name != _NSGetProgname() || *name != getprogname() || strcmp(*name, "sdk-program")) return 14;
    setprogname(initial);
    if (argc == 2) return matches(argv[1]) ? 0 : 1;
    // Both the vector length and the number of large strings change after
    // provider startup. Neither may shift the child's bound addresses.
    char payload[5001];
    memset(payload, 'x', sizeof payload - 1);
    payload[sizeof payload - 1] = 0;
    if (setenv("SDK_FORK_ENV", "parent", 1) || setenv("SDK_FORK_PAYLOAD", payload, 1) ||
        unsetenv("SDK_OVERLAY")) return 2;
    char ***original = _NSGetEnviron();
    if (!original || *original != environ) return 3;
    char **saved = *original;
    const char *saved_payload = getenv("SDK_FORK_PAYLOAD");
    if (!saved_payload) return 3;
    const char *mode = getenv("ALCHEMY_FORK_MODE");
    const int process_mode = mode && !strcmp(mode, "process");
    const int worker_mode = mode && !strcmp(mode, "worker");
    if (!process_mode && !worker_mode) return 27;
    pid_t pid = fork();
    if (!pid) {
        char ***slot = _NSGetEnviron();
        const char *inherited = getenv("SDK_FORK_PAYLOAD");
        if (!slot || !*slot || !matches("parent") || !inherited || strcmp(inherited, payload)) _exit(4);
        // A process fork keeps the original cell, vector and cached string
        // pointers valid. A worker has its own cell in the same address space.
        if ((process_mode && slot != original) || (worker_mode && slot == original)) _exit(24);
        if (slot == original && (*slot != saved || inherited != saved_payload)) _exit(18);
        // A fork worker must own the strings too, before any call to setenv.
        char **entry = *slot;
        while (*entry && strcmp(*entry, "SDK_FORK_ENV=parent")) ++entry;
        if (!*entry) _exit(17);
        (*entry)[sizeof("SDK_FORK_ENV=") - 1] = 'P';
        if (!matches("Parent") || setenv("SDK_FORK_ENV", "local", 1) || slot != _NSGetEnviron()) _exit(15);
        entry = *slot;
        while (*entry && strcmp(*entry, "SDK_FORK_ENV=local")) ++entry;
        if (!*entry || unsetenv("SDK_FORK_ENV") || getenv("SDK_FORK_ENV")) _exit(5);
        // Rust swaps the environ vector before execvp. The pointer can be
        // on the child's stack and must never leak into the parent's cell.
        char *replacement[] = {"SDK_FORK_ENV=child", "PATH=/bin:/usr/bin", NULL};
        char **previous = *slot;
        *slot = replacement;
        if (!matches("child") || setenv("SDK_FORK_ENV", "ignored", 0) || !matches("child")) _exit(6);
        char *next[] = {argv[0], "child", NULL};
        if (execvp("./missing-sdk-fork-target", next) != -1 || errno != ENOENT || !matches("child")) _exit(11);
        if (setenv("SDK_OVERLAY", "value", 1) || !matches("child") || !getenv("SDK_OVERLAY")) _exit(16);
        *slot = previous;
        if (getenv("SDK_FORK_ENV") || getenv("SDK_OVERLAY")) _exit(12);
        *slot = replacement;
        execvp(argv[0], next);
        _exit(7);
    }
    if (!reaped(pid) || *original != saved || !matches("parent") || getenv("SDK_OVERLAY")) return 8;
    // Fork with a caller-provided vector. execve's explicit envp must win,
    // and the saved table must still be readable after the replacement.
    char *args[] = {argv[0], "parent", NULL};
    char *temporary[] = {"SDK_FORK_ENV=temporary", NULL};
    *original = temporary;
    pid = fork();
    if (!pid) {
        char ***slot = _NSGetEnviron();
        if (!matches("temporary") || (slot == original && *slot != temporary)) _exit(19);
        execve(argv[0], args, saved);
        _exit(20);
    }
    if (!reaped(pid) || *original != temporary || !matches("temporary")) return 21;
    if (setenv("SDK_OVERLAY", "value", 1) || !getenv("SDK_OVERLAY")) return 22;
    *original = saved;
    if (!matches("parent") || getenv("SDK_OVERLAY")) return 23;
    if (posix_spawn(&pid, argv[0], NULL, NULL, args, NULL) || !reaped(pid)) return 9;
    if (!fork_stdio()) return 25;
    if (process_mode) {
        if (!fork_random()) return 28;
        if (at_quick_exit(quick_c) || at_quick_exit(quick_b)) return 29;
        if (!fork_quick_exit(1) || !fork_quick_exit(0)) return 30;
    }
    puts("SDK fork environment passed");
    return 0;
}
