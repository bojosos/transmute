#include <crt_externs.h>
#include <dispatch/dispatch.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <mach-o/dyld_priv.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <util.h>
#include <wchar.h>

extern char **environ;
extern void __stack_chk_fail(void) __attribute__((noreturn));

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

static int pty_refused(int expected) {
    int first = dup(0), second = dup(0);
    if (first < 0 || second < 0 || close(first) || close(second)) return 0;
    int master = -7;
    pid_t pid = forkpty(&master, NULL, NULL, NULL);
    if (!pid) _exit(80);
    if (pid != -1 || errno != expected || master != -7) return 0;
    return dup(0) == first && dup(0) == second && !close(first) && !close(second);
}

static int read_byte(int descriptor, char expected) {
    struct pollfd ready = {descriptor, POLLIN, 0};
    char value;
    return poll(&ready, 1, 5000) == 1 && read(descriptor, &value, 1) == 1 && value == expected;
}

static int fork_terminal(int process_mode) {
    if (!process_mode) return pty_refused(ENOTSUP);
    _Static_assert(sizeof(struct termios) == 72 && sizeof(struct winsize) == 8, "Darwin LP64 terminal layout");
    struct termios mode = {0};
    cfmakeraw(&mode);
    mode.c_lflag |= ISIG;
    mode.c_cc[VINTR] = 3;
    if (cfsetspeed(&mode, 38400)) return 0;
    struct winsize size = {37, 91, 0, 0};
    char name[128] = {0};
    int master = -1;
    const pid_t parent_group = getpgrp();
    pid_t pid = forkpty(&master, name, &mode, &size);
    if (pid < 0) return 0;
    if (!pid) {
        const pid_t self = getpid();
        if (master != -1 || getpgrp() != self || getsid(0) != self || tcgetpgrp(0) != self) _exit(81);
        for (int fd = 0; fd < 3; ++fd) {
            const char *path = ttyname(fd);
            if (!isatty(fd) || !path || strcmp(path, name)) _exit(82);
        }
        struct termios actual;
        struct winsize window;
        if (tcgetattr(0, &actual) || (actual.c_lflag & (ICANON | ECHO)) || actual.c_ispeed != 38400 ||
            ioctl(1, TIOCGWINSZ, &window) || window.ws_row != 37 || window.ws_col != 91) _exit(83);
        const int tty = open("/dev/tty", O_RDWR);
        if (tty < 0 || tcgetpgrp(tty) != self || close(tty)) _exit(84);
        pid_t group = parent_group;
        if (tcsetpgrp(0, group) != -1 || errno != EPERM ||
            ioctl(0, TIOCSPGRP, &group) != -1 || errno != EPERM || tcgetpgrp(0) != self) _exit(86);
        group = -1;
        if (ioctl(0, TIOCSPGRP, &group) != -1 || errno != EINVAL || tcsetpgrp(0, self)) _exit(87);
        // The child's signal mask governs VINTR. A blocked signal remains
        // pending even while this process reads and replies on the slave.
        sigset_t blocked, pending;
        if (sigemptyset(&blocked) || sigaddset(&blocked, SIGINT) ||
            sigprocmask(SIG_BLOCK, &blocked, NULL)) _exit(88);
        if (write(1, "R", 1) != 1 || !read_byte(0, 'Q')) _exit(85);
        if (sigpending(&pending) || sigismember(&pending, SIGINT) != 1) _exit(89);
        const int input = open("/dev/tty", O_RDONLY | O_NONBLOCK);
        if (input < 0 || dup2(input, 0) != 0 || close(input) || fcntl(1, F_GETFL) != O_RDWR) _exit(97);
        char *replacement[] = {(*_NSGetArgv())[0], "--fork-terminal-exec", name, NULL};
        execve(replacement[0], replacement, environ);
        _exit(93);
    }
    const int ok = master >= 0 && isatty(master) && !strncmp(name, "/dev/ttys", 9) &&
                   read_byte(master, 'R') && tcgetpgrp(master) == pid && tcgetsid(master) == pid &&
                   getpgid(pid) == pid && getsid(pid) == pid &&
                   write(master, "\003Q", 2) == 2 && read_byte(master, 'A');
    const int closed = !close(master);
    return reaped(pid) && closed && ok;
}

// A spawned guest must already own the attributes section when the parent
// returns from spawn, even if it has not imported its socket records yet.
static int spawn_terminal(char *program) {
    struct winsize size = {39, 93, 0, 0};
    int master, slave, signal_pipe[2];
    char name[128], next_name[128];
    if (openpty(&master, &slave, name, NULL, &size) || pipe(signal_pipe)) return 0;
    const int output = open(name, O_WRONLY | O_NONBLOCK | O_NOCTTY);
    if (output < 0) return 0;
    char *args[] = {program, "--spawn-terminal", name, NULL};
    posix_spawn_file_actions_t actions;
    pid_t pid;
    // Keep both ends alive in the child so closing the parent's copies
    // cannot generate a hangup. The child reads its attributes on cue.
    if (posix_spawn_file_actions_init(&actions) ||
        posix_spawn_file_actions_adddup2(&actions, signal_pipe[0], 0) ||
        posix_spawn_file_actions_adddup2(&actions, output, 1) ||
        posix_spawn_file_actions_addclose(&actions, signal_pipe[0]) ||
        posix_spawn_file_actions_addclose(&actions, signal_pipe[1]) ||
        posix_spawn_file_actions_addclose(&actions, slave) ||
        posix_spawn_file_actions_addclose(&actions, output) ||
        posix_spawn(&pid, program, &actions, NULL, args, NULL)) return 0;
    if (close(master) || close(slave) || close(output) || close(signal_pipe[0]) || posix_spawn_file_actions_destroy(&actions)) return 0;
    size.ws_row = 18;
    size.ws_col = 64;
    if (openpty(&master, &slave, next_name, NULL, &size)) return 0;
    const int distinct = strcmp(name, next_name) != 0;
    const int sent = write(signal_pipe[1], "G", 1) == 1;
    if (close(signal_pipe[1]) || close(master) || close(slave)) return 0;
    return reaped(pid) && sent && distinct;
}

static int fork_limits(char **args) {
    struct rlimit saved;
    if (getrlimit(RLIMIT_NPROC, &saved) || saved.rlim_cur < 2 ||
        sysconf(_SC_CHILD_MAX) != (long)saved.rlim_cur) return 0;
    struct rlimit limit = {1, saved.rlim_max};
    if (setrlimit(RLIMIT_NPROC, &limit) || sysconf(_SC_CHILD_MAX) != 1) return 0;
    if (!getuid()) return system("exit 0") == 0 && !setrlimit(RLIMIT_NPROC, &saved);
    if (!pty_refused(EAGAIN)) return 0;

    pid_t pid = fork();
    if (!pid) _exit(70);
    if (pid != -1 || errno != EAGAIN) return 0;
    pid = vfork();
    if (!pid) _exit(71);
    if (pid != -1 || errno != EAGAIN) return 0;
    pid_t untouched = 123;
    if (posix_spawn(&untouched, args[0], NULL, NULL, args, NULL) != EAGAIN || untouched != 123 ||
        popen("exit 0", "r") || errno != EAGAIN || system("exit 0") != -1 || errno != EAGAIN) return 0;

    limit.rlim_cur = 2;
    if (setrlimit(RLIMIT_NPROC, &limit)) return 0;
    // A failed launch must immediately give the last slot back. Replacing
    // the fork child with exec must not consume a second slot.
    const char *missing = "/missing-sdk-process-quota";
    if (posix_spawn(&untouched, missing, NULL, NULL, args, NULL) != ENOENT || untouched != 123) return 0;
    pid = fork();
    if (!pid) {
        struct rlimit inherited;
        if (getrlimit(RLIMIT_NPROC, &inherited) || inherited.rlim_cur != 2 || sysconf(_SC_CHILD_MAX) != 2) _exit(72);
        execv(args[0], args);
        _exit(73);
    }
    siginfo_t info = {0};
    if (pid < 0 || waitid(P_PID, pid, &info, WEXITED | WNOWAIT) || info.si_pid != pid || info.si_status) return 0;
    if (posix_spawn(&untouched, args[0], NULL, NULL, args, NULL) != EAGAIN || untouched != 123 || !reaped(pid)) return 0;
    if (posix_spawn(&untouched, missing, NULL, NULL, args, NULL) != ENOENT || untouched != 123) return 0;
    return !setrlimit(RLIMIT_NPROC, &saved) && sysconf(_SC_CHILD_MAX) == (long)saved.rlim_cur;
}

static int fork_crt_cells(void) {
    int *count = _NSGetArgc(), original_count = *count;
    char ***vector = _NSGetArgv(), **original_vector = *vector;
    char **name = _NSGetProgname(), *original_name = *name;
    if (!original_name || !*original_name) return 0;
    const char first = *original_name, marker = first == 'X' ? 'Y' : 'X';
    char path[] = "/tmp/parent-name";
    char *args[] = {path, "custom", NULL};
    *count = 2;
    *vector = args;
    *original_name = marker;
    setprogname(path);
    pid_t pid = fork();
    if (!pid) {
        if (_NSGetArgc() != count || _NSGetArgv() != vector || _NSGetProgname() != name) _exit(1);
        if (*count != 2 || *vector != args || strcmp((*vector)[1], "custom") ||
            *name != path + 5 || strcmp(getprogname(), "parent-name") || *original_name != marker) _exit(2);
        *count = 3;
        *vector = original_vector;
        *original_name = first;
        setprogname("/tmp/child-name");
        _exit(strcmp(getprogname(), "child-name") ? 3 : 0);
    }
    const int ok = reaped(pid) && *count == 2 && *vector == args &&
                   *name == path + 5 && *original_name == marker && !strcmp(getprogname(), "parent-name");
    *count = original_count;
    *vector = original_vector;
    *original_name = first;
    *name = original_name;
    return ok;
}

static int fork_refused(void) {
    pid_t pid = fork();
    if (!pid) _exit(1);
    if (pid > 0) { (void)reaped(pid); return 0; }
    return pid == -1 && errno == ENOTSUP;
}

// A whole-file record lock belongs to the parent, including when a child
// inherits the same anonymous file and tries to unlock it.
static int fork_record_locks(void) {
    FILE *file = tmpfile();
    if (!file) return 0;
    const int fd = fileno(file);
    struct flock range = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fd < 0 || fcntl(fd, F_SETLK, &range)) { fclose(file); return 0; }
    const pid_t pid = fork();
    if (!pid) {
        range.l_type = F_RDLCK;
        errno = 0;
        if (fcntl(fd, F_SETLK, &range) != -1 || errno != EAGAIN) _exit(72);
        range.l_type = F_UNLCK;
        if (fcntl(fd, F_SETLK, &range)) _exit(73);
        range.l_type = F_WRLCK;
        if (fcntl(fd, F_GETLK, &range) || range.l_type != F_WRLCK || range.l_pid != getppid() ||
            range.l_whence != SEEK_SET || range.l_start || range.l_len) _exit(74);
        _exit(0);
    }
    const int ok = reaped(pid);
    return !fclose(file) && ok;
}

static int fork_status_flags(char *self) {
    char name[] = "/tmp/sdk-fork-flags-XXXXXX";
    int file = mkstemp(name);
    if (file < 0) return 0;
    int independent = open(name, O_RDWR);
    int alias = dup(file), signal_pipe[2];
    if (unlink(name) || independent < 0 || alias < 0 || pipe(signal_pipe) ||
        fcntl(alias, F_SETFD, FD_CLOEXEC) || fcntl(file, F_GETFD) ||
        write(file, "a", 1) != 1 || lseek(alias, 0, SEEK_SET)) return 0;
    int reader = dup(signal_pipe[0]);
    if (reader < 0) return 0;
    pid_t pid = fork();
    if (!pid) {
        // The parent changes the status only after fork has returned.
        if (!read_byte(reader, 'G') || fcntl(file, F_GETFL) != (O_RDWR | O_NONBLOCK) ||
            fcntl(independent, F_GETFL) != O_RDWR || fcntl(alias, F_GETFD) != FD_CLOEXEC) _exit(70);
        if (fcntl(file, F_SETFL, O_APPEND) || fcntl(alias, F_GETFL) != (O_RDWR | O_APPEND) ||
            fcntl(alias, F_SETFD, 0) || fcntl(reader, F_SETFL, O_NONBLOCK)) _exit(71);
        _exit(0);
    }
    if (pid < 0 || fcntl(alias, F_SETFL, O_NONBLOCK) || write(signal_pipe[1], "G", 1) != 1 ||
        !reaped(pid) || fcntl(file, F_GETFL) != (O_RDWR | O_APPEND) ||
        fcntl(alias, F_GETFD) != FD_CLOEXEC || fcntl(independent, F_GETFL) != O_RDWR ||
        fcntl(signal_pipe[0], F_GETFL) != O_NONBLOCK) return 0;
    char data[5];
    if (read(signal_pipe[0], data, 1) != -1 || errno != EAGAIN ||
        close(signal_pipe[0]) || close(signal_pipe[1]) || close(reader) ||
        write(alias, "b", 1) != 1 || pwrite(file, "X", 1, 0) != 1 ||
        lseek(file, 0, SEEK_CUR) != 2 || lseek(file, 0, SEEK_SET)) return 0;

    // A shell builtin must append at EOF. The exec'd guest clears the same
    // open description's flag through a descriptor made by the shell.
    posix_spawn_file_actions_t actions;
    char *args[] = {"sh", "-c", "echo c >&8 && exec \"$1\" --shared-file 9>&8", "sh", self, NULL};
    if (posix_spawn_file_actions_init(&actions) || posix_spawn_file_actions_adddup2(&actions, file, 8)) return 0;
    int error = posix_spawn(&pid, "/bin/sh", &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    return !error && reaped(pid) && fcntl(alias, F_GETFL) == O_RDWR &&
           read(independent, data, sizeof data) == 4 && !memcmp(data, "Xbc\n", 4) &&
           !close(file) && !close(alias) && !close(independent);
}

static int fork_directory_fds(void) {
    char root[] = "/tmp/sdk-fork-dir-XXXXXX", path[64], moved[64];
    if (!mkdtemp(root)) return 0;
    snprintf(path, sizeof path, "%s/current", root);
    snprintf(moved, sizeof moved, "%s/original", root);
    int ok = 0, plain = -1, dir = -1, item = -1;
    if (mkdir(path, 0700)) goto done;
    plain = open(path, O_RDONLY | O_CLOEXEC);
    dir = open(path, O_RDONLY | O_DIRECTORY);
    if (plain < 0 || dir < 0 || fcntl(plain, F_SETFL, O_NONBLOCK)) goto done;
    item = openat(dir, "item", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (item < 0 || write(item, "x", 1) != 1 || close(item)) goto done;
    item = -1;
    pid_t pid = fork();
    if (!pid) {
        if (fcntl(plain, F_GETFD) != FD_CLOEXEC || fcntl(plain, F_GETFL) != O_NONBLOCK ||
            fcntl(dir, F_GETFD) || fcntl(dir, F_GETFL)) _exit(66);
        char byte;
        int file = openat(plain, "item", O_RDONLY);
        if (file < 0 || read(file, &byte, 1) != 1 || byte != 'x' || close(file) ||
            unlinkat(dir, "item", 0) || close(plain) || close(dir)) _exit(67);
        _exit(0);
    }
    if (!reaped(pid) || fcntl(plain, F_GETFD) != FD_CLOEXEC) goto done;
    item = openat(dir, "item", O_RDONLY);
    if (item != -1 || errno != ENOENT) goto done;
    // A getdirentries offset can be shared across descriptors. Refusal
    // must not change the parent's active kernel cursor.
    if (lseek(dir, 1, SEEK_SET) != 1 || !fork_refused() || lseek(dir, 0, SEEK_CUR) != 1 ||
        close(dir)) goto done;
    dir = -1;
    // A DIR has a private listing. Neither process should see the file
    // created after opendir, even after a rewind in the child.
    DIR *stream = opendir(path);
    if (!stream) goto done;
    struct dirent *first = readdir(stream);
    if (!first || strcmp(first->d_name, ".") || telldir(stream) != 1) goto done;
    const ino_t inode = first->d_ino;
    item = openat(plain, "item", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (item < 0 || close(item)) goto done;
    item = -1;
    pid = fork();
    if (!pid) {
        if (first->d_ino != inode || strcmp(first->d_name, ".") || telldir(stream) != 1 ||
            readdir(stream) != first || strcmp(first->d_name, "..") || readdir(stream)) _exit(68);
        rewinddir(stream);
        if (readdir(stream) != first || first->d_ino != inode || !readdir(stream) || readdir(stream) ||
            closedir(stream)) _exit(69);
        _exit(0);
    }
    if (!reaped(pid) || first->d_ino != inode || strcmp(first->d_name, ".") || telldir(stream) != 1 ||
        readdir(stream) != first || strcmp(first->d_name, "..") || readdir(stream) || closedir(stream) ||
        unlinkat(plain, "item", 0)) goto done;
    // Replacing the path must not silently retarget the original descriptor.
    if (rename(path, moved) || !fork_refused() || mkdir(path, 0700) || !fork_refused()) goto done;
    ok = 1;
done:
    if (item >= 0) close(item);
    if (dir >= 0) close(dir);
    if (plain >= 0) {
        if (!ok) unlinkat(plain, "item", 0);
        close(plain);
    }
    rmdir(moved);
    rmdir(path);
    return !rmdir(root) && ok;
}

// A loader callback has guest depth one, just like main, but still needs
// the host's pending constructor loop to return to the entry point.
static int startup_refused;
__attribute__((constructor)) static void fork_during_startup(void) {
    const char *mode = getenv("ALCHEMY_FORK_MODE");
    if (mode && (!strcmp(mode, "process") || !strcmp(mode, "auto")) && *_NSGetArgc() == 1)
        startup_refused = fork_refused();
}

static int callback_result;
static int compare_with_fork(const void *left, const void *right) {
    if (!callback_result) callback_result = fork_refused() ? 1 : -1;
    return *(const int *)left - *(const int *)right;
}

static int fork_objc_pools(int process_mode) {
    void *(*push)(void) = (void *(*)(void))dlsym(RTLD_DEFAULT, "objc_autoreleasePoolPush");
    void (*pop)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "objc_autoreleasePoolPop");
    if (!push || !pop) return 0;
    void *outer = push(), *inner = push(), *retired = push();
    if (!outer || !inner || !retired || outer == inner || inner == retired || outer == retired) return 0;
    pop(retired);
    pid_t pid = fork();
    if (!pid) {
        // Only a process has independent ObjC state. The worker's restriction
        // against calling libobjc before exec remains in force.
        if (!process_mode) _exit(0);
        pop(inner);
        pop(outer);
        void *fresh = push();
        if (!fresh || fresh == outer || fresh == inner || fresh == retired) _exit(1);
        pop(fresh);
        _exit(0);
    }
    if (!reaped(pid)) return 0;
    pop(inner);
    pop(outer);
    if (!process_mode) return 1;

    // A guest comparator has a pending host continuation, even with no pool.
    int pair[] = {2, 1};
    qsort(pair, 2, sizeof *pair, compare_with_fork);
    if (callback_result != 1 || pair[0] != 1 || pair[1] != 2) return 0;

    void *(*lookup)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "objc_getClass");
    void *(*alloc)(void *) = (void *(*)(void *))dlsym(RTLD_DEFAULT, "objc_alloc");
    void *(*release_later)(void *) = (void *(*)(void *))dlsym(RTLD_DEFAULT, "objc_autorelease");
    if (!lookup || !alloc || !release_later) return 0;
    void *root = lookup("NSObject");
    if (!root) return 0;
    outer = push();
    void *object = alloc(root);
    if (!object || release_later(object) != object) return 0;
    inner = push(); // An empty top pool cannot hide pending releases below it.
    if (!fork_refused()) return 0;
    pop(inner);
    pop(outer);
    // Keep this last. Normal thread cleanup owns the unpooled release.
    object = alloc(root);
    return object && release_later(object) == object && fork_refused();
}

static int fork_tagged_number(void) {
    void *(*lookup)(const char *) = dlsym(RTLD_DEFAULT, "objc_getClass");
    void *(*selector)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
    void *(*make)(void *, void *, int) = dlsym(RTLD_DEFAULT, "objc_msgSend");
    int (*value)(void *, void *) = dlsym(RTLD_DEFAULT, "objc_msgSend");
    const uint64_t *mask = dlsym(RTLD_DEFAULT, "objc_debug_taggedpointer_mask");
    if (!lookup || !selector || !make || !value || !mask) return 0;
    if (!*mask) return 1; // Explicitly disabled by the runtime settings.
    void *number = make(lookup("NSNumber"), selector("numberWithInt:"), -731);
    if (!((uintptr_t)number & *mask) || value(number, selector("intValue")) != -731) return 0;
    pid_t pid = fork();
    if (!pid) {
        // Exercise the new process's decoder on the inherited bits, and
        // its encoder on an independent construction of the same value.
        if (value(number, selector("intValue")) != -731) _exit(1);
        _exit(make(lookup("NSNumber"), selector("numberWithInt:"), -731) == number ? 0 : 2);
    }
    return reaped(pid) && value(number, selector("intValue")) == -731;
}

// Trigger +initialize only in the parent. A fork worker may inspect TSD,
// but must not call into the Objective-C runtime before exec.
static int fork_objc_data(int worker) {
    void *(*lookup)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "objc_getClass");
    void *(*selector)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "sel_registerName");
    void *(*send)(void *, void *) = (void *(*)(void *, void *))dlsym(RTLD_DEFAULT, "objc_msgSend");
    if (!lookup || !selector || !send) return 0;
    void *root = lookup("NSObject");
    if (!root || send(root, selector("class")) != root) return 0;
    struct initialization { int capacity; void **entries; };
    struct objc_data { struct initialization *list; };
    struct objc_data *parent = pthread_getspecific(40);
    if (!parent || !parent->list || parent->list->capacity <= 0 ||
        !parent->list->entries || parent->list->entries[0]) return 0;
    pid_t pid = fork();
    if (!pid) {
        struct objc_data *child = pthread_getspecific(40);
        if (!child || !child->list || child->list->capacity <= 0 ||
            !child->list->entries || child->list->entries[0]) _exit(1);
        if (worker && (parent == child || parent->list == child->list ||
                       parent->list->entries == child->list->entries)) _exit(2);
        child->list->entries[0] = root;
        _exit(0);
    }
    return reaped(pid) && pthread_getspecific(40) == parent && !parent->list->entries[0];
}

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

// kqueues disappear at fork, whereas FD_CLOEXEC takes effect only at exec.
static int fork_kqueue(void) {
    int kq = kqueue(), p[2];
    if (kq < 0) return 0;
    int alias = dup(kq);
    if (alias < 0 || pipe(p) || fcntl(p[1], F_SETFD, FD_CLOEXEC)) return 0;
    struct kevent64_s change, event;
    EV_SET64(&change, 7, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, NULL, 0, 0);
    if (kevent64(kq, &change, 1, NULL, 0, 0, NULL)) return 0;
    pid_t pid = fork();
    if (!pid) {
        if (fcntl(kq, F_GETFD) != -1 || errno != EBADF ||
            fcntl(alias, F_GETFD) != -1 || errno != EBADF) _exit(1);
        if (fcntl(p[1], F_GETFD) != FD_CLOEXEC || write(p[1], "k", 1) != 1) _exit(2);
        _exit(0);
    }
    return !close(p[1]) && reaped(pid) && pipe_equals(p[0], "k") &&
           kevent64(alias, NULL, 0, &event, 1, KEVENT_FLAG_IMMEDIATE, NULL) == 1 &&
           event.filter == EVFILT_USER && event.ident == 7 && !close(alias) && !close(kq);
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

// FILE state is private. The underlying file position, including through a
// dup alias, is shared. Only exec consumes the close-on-exec flag.
static int fork_file_streams(void) {
    FILE *file = tmpfile();
    if (!file || setvbuf(file, NULL, _IOFBF, 32) || fputs("abc", file) < 0 ||
        fseek(file, 0, SEEK_SET)) return 0;
    int alias = dup(fileno(file)), p[2];
    if (alias < 0 || fcntl(alias, F_SETFD, FD_CLOEXEC) || pipe(p)) return 0;
    FILE *input = fdopen(alias, "r");
    FILE *output = fdopen(p[1], "w");
    FILE *sink = fopen("/dev/null", "w");
    char line[32];
    if (!input || !output || !sink || fgetc(input) != 'a' || ungetc('!', input) != '!' ||
        setvbuf(output, line, _IOLBF, sizeof line) || fputs("held-", output) < 0) return 0;
    pid_t pid = fork();
    if (!pid) {
        if (input->_file != alias || fileno(input) != alias || fcntl(alias, F_GETFD) != FD_CLOEXEC ||
            fwide(input, 0) >= 0 || fgetc(input) != '!' || fgetc(input) != 'b' || ftell(file) != 2)
            _exit(70);
        if (output->_bf._base != (unsigned char *)line || output->_p != (unsigned char *)line + 5 ||
            fputs("child\n", output) < 0 || fclose(output) || fclose(input) || fclose(file) ||
            fputs("child", sink) < 0 || fclose(sink)) _exit(71);
        _exit(0);
    }
    return reaped(pid) && fcntl(alias, F_GETFD) == FD_CLOEXEC && ftell(file) == 2 &&
           fgetc(input) == '!' && fgetc(input) == 'c' && !fclose(input) && !fclose(file) &&
           fputs("parent", sink) >= 0 && !fclose(sink) &&
           fputs("parent\n", output) >= 0 && !fclose(output) &&
           pipe_equals(p[0], "held-child\nheld-parent\n");
}

static int count_bytes(void *cookie, const char *data, int count) {
    (void)data;
    *(int *)cookie += count;
    return count;
}

static int fork_stream_refusals(void) {
    int bytes = 0;
    FILE *callback = fwopen(&bytes, count_bytes);
    if (!callback || !fork_refused() || fputs("ok", callback) < 0 || fclose(callback) || bytes != 2) return 0;
    FILE *command = popen("echo hello", "r");
    char line[16];
    if (!command || !fork_refused() || !fgets(line, sizeof line, command) ||
        strcmp(line, "hello\n") || pclose(command)) return 0;
    // A live FILE whose descriptor is missing cannot be restored. Repair
    // it in the parent and verify that the refused fork left it intact.
    FILE *file = tmpfile();
    if (!file) return 0;
    int fd = fileno(file), saved = dup(fd);
    return saved >= 0 && !close(fd) && fork_refused() && dup2(saved, fd) == fd &&
           !close(saved) && fputs("ok", file) >= 0 && !fclose(file);
}

static int fork_wide_input(void) {
    int pair[2];
    if (!setlocale(LC_CTYPE, "ja_JP.eucJP") || pipe(pair) || fcntl(pair[0], F_SETFL, O_NONBLOCK)) return 0;
    FILE *partial = fdopen(pair[0], "r");
    FILE *pushed = fdopen(dup(pair[0]), "r");
    if (!partial || !pushed || write(pair[1], "\x8f\x00", 2) != 2) return 0;
    // Two FILEs on the same open pipe have independent decoder states.
    // The trailing zero is payload, not the end of the pending character.
    errno = 0;
    if (fgetwc(partial) != WEOF || errno != EAGAIN || !ferror(partial) || feof(partial) ||
        ungetwc(0x8fa1a2, pushed) != 0x8fa1a2 || !setlocale(LC_CTYPE, "C")) return 0;
    const pid_t child = fork();
    if (!child) {
        if (!ferror(partial) || feof(partial) || fwide(partial, 0) <= 0 ||
            getwc(pushed) != 0x8fa1a2 || ferror(pushed)) _exit(80);
        clearerr(partial);
        if (write(pair[1], "C", 1) != 1 || getwc(partial) != 0x8f0043 || ferror(partial) ||
            fclose(partial) || fclose(pushed) || close(pair[1])) _exit(81);
        _exit(0);
    }
    if (!reaped(child) || !ferror(partial) || getwc(pushed) != 0x8fa1a2) return 0;
    clearerr(partial);
    return write(pair[1], "P", 1) == 1 && getwc(partial) == 0x8f0050 && !ferror(partial) &&
           !fclose(partial) && !fclose(pushed) && !close(pair[1]);
}

static int fork_stdio_input(void) {
    int empty[2], saved_in = dup(0), saved_out = dup(1);
    if (saved_in < 0 || saved_out < 0 || pipe(empty) || close(empty[1]) ||
        dup2(empty[0], 0) != 0 || close(empty[0])) return 0;
    // EOF on the empty pipe and a failed write are independent sticky flags.
    if (fgetc(stdin) != EOF || fputc('!', stdin) != EOF || !feof(stdin) || !ferror(stdin)) return 0;
    pid_t pid = fork();
    if (!pid) {
        if (!feof(stdin) || !ferror(stdin) || (stdin->_flags & 0x60) != 0x60) _exit(40);
        clearerr(stdin);
        if (feof(stdin) || ferror(stdin) || (stdin->_flags & 0x60)) _exit(41);
        _exit(0);
    }
    if (!reaped(pid) || !feof(stdin) || !ferror(stdin)) return 0;

    // A pushed NUL clears EOF only. Reopen stdout for reading to check that
    // the child retains its new access mode and its bound wide encoding.
    if (ungetc(0, stdin) != 0 || feof(stdin) || !ferror(stdin) ||
        freopen("/dev/zero", "r", stdout) != stdout || !setlocale(LC_CTYPE, "en_US.UTF-8") ||
        ungetwc(0x1f642, stdout) != 0x1f642 || !setlocale(LC_CTYPE, "C")) return 0;
    pid = fork();
    if (!pid) {
        if (feof(stdin) || !ferror(stdin) || (stdin->_flags & 0x60) != 0x40 ||
            fgetc(stdin) != 0 || ungetc('c', stdin) != 'c') _exit(42);
        // The second getwc must read the inherited descriptor itself.
        if ((stdout->_flags & 0x1c) != 4 || fwide(stdout, 0) <= 0 ||
            getwc(stdout) != 0x1f642 || getwc(stdout) != 0 || ferror(stdout) ||
            ungetwc(0x20ac, stdout) != 0x20ac) _exit(43);
        _exit(0);
    }
    if (!reaped(pid) || fgetc(stdin) != 0 || getwc(stdout) != 0x1f642 || getwc(stdout) != 0) return 0;
    clearerr(stdin);
    return freopen("/dev/null", "w", stdout) == stdout &&
           dup2(saved_in, 0) == 0 && dup2(saved_out, 1) == 1 && !close(saved_in) && !close(saved_out);
}

// Prime the generator before fork. The marker also rules out a false pass
// if the child got a private copy of the zero-filled anonymous mapping.
static int fork_random(void) {
    // Binding the uniform API also exercises the full provider installation
    // path. Its startup temporaries must not prevent a plain C process fork.
    if (arc4random_uniform(17) >= 17) return 0;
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

enum abort_case { direct, stack_check, caught, thread, queue };

static void exit_on_abort(int signo) { _Exit(signo == SIGABRT ? 134 : 1); }
static void *abort_thread(void *arg) { (void)arg; abort(); }
static void abort_queue(void *arg) { (void)arg; abort(); }

static int fork_abort(enum abort_case how) {
    pid_t pid = fork();
    if (!pid) {
        if (how == direct) abort();
        if (how == stack_check || how == caught) {
            if (signal(SIGABRT, exit_on_abort) == SIG_ERR) _Exit(1);
            if (how == stack_check) __stack_chk_fail();
            sigset_t blocked;
            if (sigemptyset(&blocked) || sigaddset(&blocked, SIGABRT) ||
                sigprocmask(SIG_BLOCK, &blocked, NULL)) _Exit(1);
            abort();
        }
        if (how == thread) {
            pthread_t tid;
            if (signal(SIGABRT, SIG_IGN) == SIG_ERR || pthread_create(&tid, NULL, abort_thread, NULL)) _Exit(1);
        } else {
            dispatch_queue_t work = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
            if (!work) _Exit(1);
            dispatch_async_f(work, NULL, abort_queue);
        }
        pause();
        _Exit(1);
    }
    // The handler's ordinary exit(134) and a fatal SIGABRT have the same
    // shell status but waitpid must distinguish them.
    if (how == caught) return reaped_as(pid, 134);
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

static int fork_named_semaphore(void) {
    char name[32];
    snprintf(name, sizeof name, "/sdk-fork-%d", (int)getpid());
    sem_t *first = sem_open(name, O_CREAT | O_EXCL, 0600, 1U);
    if (first == SEM_FAILED) return 58;
    sem_t *second = sem_open(name, 0);
    if (second == SEM_FAILED || sem_unlink(name)) return 59;
    // The old permits belong to the unlinked semaphore. Reusing the name
    // must not retarget either inherited handle in the child.
    errno = 0;
    if (sem_open(name, 0) != SEM_FAILED || errno != ENOENT) return 69;
    sem_t *replacement = sem_open(name, O_CREAT | O_EXCL, 0600, 0U);
    if (replacement == SEM_FAILED) return 70;
    pid_t pid = fork();
    if (!pid) {
        if (sem_close(first) || sem_trywait(second)) _exit(71);
        sem_t *latest = sem_open(name, 0);
        if (latest == SEM_FAILED || sem_post(latest) || sem_close(latest)) _exit(72);
        if (sem_close(replacement) || sem_close(second)) _exit(73);
        _exit(0);
    }
    if (!reaped(pid) || sem_trywait(first) != -1 || errno != EAGAIN) return 74;
    if (sem_post(second) || sem_trywait(first) || sem_trywait(replacement) ||
        sem_close(first) || sem_close(second) || sem_unlink(name) || sem_close(replacement)) return 75;
    return 0;
}

static int fork_automatic(void) {
    if (!startup_refused) return 50;
    DIR *dir = opendir(".");
    if (!dir || !readdir(dir)) return 51;
    pid_t pid = fork();
    if (!pid) _exit(telldir(dir) != 1 || !readdir(dir) || closedir(dir));
    if (!reaped(pid) || telldir(dir) != 1 || !readdir(dir) || closedir(dir)) return 52;
    // Releasing temporary host resources re-enables capture. A worker
    // cannot satisfy the shared-page and child-only exit-handler checks.
    if (!fork_random()) return 53;
    if (at_quick_exit(quick_c) || at_quick_exit(quick_b) ||
        !fork_quick_exit(1) || !fork_quick_exit(0)) return 54;
    if (!fork_abort(thread) || !fork_abort(queue)) return 55;
    if (!fork_terminal(1)) return 56;
    void *handle = dlopen(NULL, RTLD_LAZY);
    if (!handle || !fork_refused() || dlclose(handle) || !fork_refused()) return 57;
    puts("SDK fork environment passed");
    return 0;
}

static int fork_dispatch_state(void) {
    // None of these dispatch operations starts a worker. The live host
    // records themselves prevent a child from resuming safely.
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(1);
    if (!semaphore || !fork_refused() || dispatch_semaphore_wait(semaphore, DISPATCH_TIME_NOW)) return 60;
    dispatch_release(semaphore);
    dispatch_group_t group = dispatch_group_create();
    if (!group || !fork_refused() || dispatch_group_wait(group, DISPATCH_TIME_NOW)) return 61;
    dispatch_release(group);
    dispatch_queue_t target = dispatch_queue_create("sdk.fork", DISPATCH_QUEUE_SERIAL);
    if (!target || !fork_refused() || strcmp(dispatch_queue_get_label(target), "sdk.fork")) return 62;
    dispatch_release(target);
    target = dispatch_get_main_queue();
    int key = 0;
    dispatch_queue_set_specific(target, &key, &key, NULL);
    if (!fork_refused() || dispatch_queue_get_specific(target, &key) != &key) return 63;
    dispatch_queue_set_specific(target, &key, NULL, NULL);
    return 0;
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
    if (argc == 3 && !strcmp(argv[1], "--fork-terminal-exec")) {
        // The guest PID and controlling session belong to the process,
        // even when a different host process is executing its new image.
        const pid_t self = getpid();
        const int tty = open("/dev/tty", O_RDWR);
        if (tty < 0 || tcgetsid(tty) != self || tcgetpgrp(0) != self || getsid(0) != self) return 94;
        if (fcntl(0, F_GETFL) != (O_RDONLY | O_NONBLOCK) || fcntl(tty, F_GETFL) != O_RDWR ||
            write(0, "x", 1) != -1 || errno != EBADF) return 98;
        const char *path = ttyname(tty);
        if (!path || strcmp(path, argv[2]) || close(tty)) return 95;
        return write(2, "A", 1) == 1 ? 0 : 96;
    }
    if (argc == 3 && !strcmp(argv[1], "--spawn-terminal")) {
        struct winsize size;
        if (!read_byte(0, 'G') || !isatty(1)) return 90;
        char byte;
        if (fcntl(1, F_GETFL) != (O_WRONLY | O_NONBLOCK) || read(1, &byte, 1) != -1 || errno != EBADF) return 99;
        const char *path = ttyname(1);
        if (!path || strcmp(path, argv[2])) return 91;
        return !ioctl(1, TIOCGWINSZ, &size) && size.ws_row == 39 && size.ws_col == 93 ? 0 : 92;
    }
    if (argc == 2 && !strcmp(argv[1], "--shared-file"))
        return fcntl(9, F_GETFL) == (O_RDWR | O_APPEND) &&
               !fcntl(9, F_SETFL, 0) && fcntl(8, F_GETFL) == O_RDWR ? 0 : 72;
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
    if (!fork_record_locks()) return 68;
    const char *mode = getenv("ALCHEMY_FORK_MODE");
    if (mode && (!strcmp(mode, "process") || !strcmp(mode, "auto"))) {
        int error = fork_dispatch_state();
        if (error) return error;
        error = fork_named_semaphore();
        if (error) return error;
        if (!fork_stream_refusals()) return 64;
        if (!fork_file_streams()) return 65;
        if (!fork_directory_fds()) return 66;
        if (!fork_status_flags(argv[0])) return 67;
        if (!strcmp(mode, "auto")) return fork_automatic();
    }
    const int process_mode = mode && !strcmp(mode, "process");
    const int worker_mode = mode && !strcmp(mode, "worker");
    if (!process_mode && !worker_mode) return 27;
    if (process_mode && !startup_refused) return 38;
    const struct mach_header *provider = NULL;
    Dl_info image = {0};
    if (process_mode) {
        provider = dyld_image_header_containing_address(&environ);
        if (!provider || !dladdr(provider, &image) || image.dli_fbase != provider ||
            !image.dli_fname || strcmp(image.dli_fname, "/usr/lib/libSystem.B.dylib")) return 43;
    }
    pid_t pid = fork();
    if (!pid) {
        if (process_mode) {
            // Read inherited pointers before giving dyld a chance to create a fresh header.
            memcpy(&magic, provider, sizeof magic);
            if (magic != 0xfeedfacf || strcmp(image.dli_fname, "/usr/lib/libSystem.B.dylib") ||
                dyld_image_header_containing_address(&environ) != provider ||
                dyld_image_header_containing_address(image.dli_fname) != provider) _exit(43);
        }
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
    if (!fork_limits(args)) return 44;
    if (!fork_terminal(process_mode)) return 45;
    if (!spawn_terminal(argv[0])) return 46;
    if (posix_spawn(&pid, argv[0], NULL, NULL, args, NULL) || !reaped(pid)) return 9;
    if (!fork_stdio()) return 25;
    if (!fork_abort(direct)) return 31;
    if (!fork_abort(stack_check)) return 32;
    if (process_mode) {
        if (!fork_crt_cells()) return 40;
        if (!fork_kqueue()) return 41;
        if (!fork_stdio_input()) return 39;
        if (!fork_wide_input()) return 48;
        if (!fork_abort(caught)) return 33;
        if (!fork_abort(thread)) return 34;
        if (!fork_abort(queue)) return 35;
        if (!fork_random()) return 28;
        if (at_quick_exit(quick_c) || at_quick_exit(quick_b)) return 29;
        if (!fork_quick_exit(1) || !fork_quick_exit(0)) return 30;
    }
    if (!fork_objc_data(worker_mode)) return 36;
    if (process_mode && !fork_tagged_number()) return 47;
    // The final pool check deliberately leaves an unpooled release pending.
    // Process fork must be refused for the rest of this thread's lifetime.
    if (!fork_objc_pools(process_mode)) return 37;
    puts("SDK fork environment passed");
    return 0;
}
