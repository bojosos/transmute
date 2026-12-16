#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc/malloc.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <spawn_private.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <subsystem.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

_Static_assert(sizeof(posix_spawnattr_t) == 8 && sizeof(posix_spawn_file_actions_t) == 8, "spawn handles");
_Static_assert(sizeof(struct rlimit) == 16 && sizeof(struct rusage) == 144, "resource ABI");
_Static_assert(offsetof(struct rusage, ru_stime) == 16 && sizeof(siginfo_t) == 104, "wait ABI");
_Static_assert(sizeof(struct utsname) == 1280 && offsetof(struct utsname, machine) == 1024, "uname ABI");
_Static_assert(sizeof(struct loadavg) == 24 && offsetof(struct loadavg, fscale) == 16, "loadavg ABI");
_Static_assert(sizeof(malloc_zone_malloc_options_t) == 8 && sizeof(malloc_type_id_t) == 8, "malloc options ABI");
_Static_assert(offsetof(struct termios, c_ispeed) == 56 && offsetof(struct termios, c_ospeed) == 64, "termios speeds");
_Static_assert(PIPE_BUF == 512, "Darwin atomic pipe write limit");

static int terminal_errors(int fd, int expected) {
    return tcgetsid(fd) == -1 && errno == expected &&
           tcdrain(fd) == -1 && errno == expected &&
           tcflush(fd, TCOFLUSH) == -1 && errno == expected &&
           tcflow(fd, TCOON) == -1 && errno == expected &&
           tcsendbreak(fd, 0) == -1 && errno == expected;
}

static int terminal_full_table(const char *name, int last) {
    struct rlimit saved;
    if (getrlimit(RLIMIT_NOFILE, &saved)) return 0;
    // The most recent open filled the lowest available slot.
    const struct rlimit limit = {(rlim_t)(last + 1), saved.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &limit)) return 0;
    const int fd = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
    const int full = fd == -1 && errno == EMFILE;
    if (fd >= 0) close(fd);
    return !setrlimit(RLIMIT_NOFILE, &saved) && full;
}

static int shell_terminal_child(void) {
    char byte;
    if (!isatty(0) || !isatty(1) ||
        fcntl(0, F_GETFL) != (O_WRONLY | O_NONBLOCK) ||
        fcntl(1, F_GETFL) != (O_RDONLY | O_NONBLOCK) ||
        read(0, &byte, 1) != -1 || errno != EBADF ||
        write(1, "x", 1) != -1 || errno != EBADF) return 118;
    return read(1, &byte, 1) == 1 && byte == 'B' ? 0 : 119;
}

static int shell_terminal(char *self, int master, int slave, int reader, int writer) {
    // Deliberately reverse stdin and stdout. A denied read must leave the
    // line for the correctly directed duplicate and the next byte for exec.
    char script[] = "echo denied && exit 120; pwd && exit 121; read -r denied && exit 122; "
                    ": 2>/dev/null 5>&1 && exit 123; : 2>/dev/null 5<&0 && exit 124; "
                    "exec 3<&1 4>&0 || exit 125; "
                    "read -r word <&3 && [ \"$word\" = A ] || exit 126; "
                    "echo -n X >&4 || exit 127; "
                    "exec \"$1\" check-shell-pty 0>&4 1<&3 3<&- 4>&-";
    char *args[] = {"sh", "-c", script, "sh", self, NULL};
    struct pollfd ready = {reader, POLLIN, 0};
    posix_spawn_file_actions_t actions;
    if (write(master, "A\nB", 3) != 3 || poll(&ready, 1, 5000) != 1 ||
        posix_spawn_file_actions_init(&actions) ||
        posix_spawn_file_actions_adddup2(&actions, writer, STDIN_FILENO) ||
        posix_spawn_file_actions_adddup2(&actions, reader, STDOUT_FILENO) ||
        posix_spawn_file_actions_addclose(&actions, master) ||
        posix_spawn_file_actions_addclose(&actions, slave) ||
        posix_spawn_file_actions_addclose(&actions, reader) ||
        posix_spawn_file_actions_addclose(&actions, writer)) return 115;
    pid_t pid;
    int status;
    const int error = posix_spawn(&pid, "/bin/sh", &actions, NULL, args, environ);
    if (posix_spawn_file_actions_destroy(&actions) || error ||
        waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 116;
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    ready.fd = master;
    ready.revents = 0;
    char result;
    return poll(&ready, 1, 5000) == 1 && read(master, &result, 1) == 1 && result == 'X' ? 0 : 117;
}

static int check_terminal(char *self) {
    int channel[2];
    if (pipe(channel) || !terminal_errors(channel[0], ENOTTY) || close(channel[0]) ||
        !terminal_errors(channel[0], EBADF) || !terminal_errors(-1, EBADF) || close(channel[1])) return 100;

    const int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) || unlockpt(master)) return 101;
    char name[128], actual[128];
    const char *path = ptsname(master);
    if (!path || ptsname_r(master, name, sizeof name) || strcmp(name, path) ||
        ioctl(master, TIOCPTYGNAME, actual) || strcmp(name, actual)) return 102;
    // Failed opens must neither consume the unopened slave nor alter an
    // existing descriptor's status flags.
    if (!terminal_full_table(name, master)) return 111;
    const int slave = open(name, O_RDWR | O_NOCTTY);
    pid_t sid = -1;
    if (slave < 0 || tcgetsid(slave) != -1 || errno != ENOTTY ||
        ioctl(master, TIOCGSID, &sid) != -1 || errno != ENOTTY || sid != -1) return 103;
    if (!terminal_full_table(name, slave) || fcntl(slave, F_GETFL) != O_RDWR) return 112;
    const int reader = open(name, O_RDONLY | O_NOCTTY | O_NONBLOCK);
    const int writer = open(name, O_WRONLY | O_NOCTTY | O_NONBLOCK);
    const int alias = dup(writer);
    char byte;
    if (reader < 0 || writer < 0 || alias < 0 ||
        fcntl(reader, F_GETFL) != (O_RDONLY | O_NONBLOCK) ||
        fcntl(alias, F_GETFL) != (O_WRONLY | O_NONBLOCK) ||
        fcntl(slave, F_GETFL) != O_RDWR ||
        read(alias, &byte, 1) != -1 || errno != EBADF ||
        write(reader, "x", 1) != -1 || errno != EBADF) return 113;
    int blocking = 0;
    if (ioctl(alias, FIONBIO, &blocking) || fcntl(writer, F_GETFL) != O_WRONLY ||
        fcntl(reader, F_GETFL) != (O_RDONLY | O_NONBLOCK) ||
        fcntl(writer, F_SETFL, O_WRONLY | O_NONBLOCK) ||
        fcntl(alias, F_GETFL) != (O_WRONLY | O_NONBLOCK) ||
        close(alias)) return 114;

    struct termios mode;
    if (tcgetattr(slave, &mode) || cfsetspeed(&mode, B38400) ||
        cfgetispeed(&mode) != EXTB || cfgetospeed(&mode) != EXTB) return 104;
    if (cfsetispeed(&mode, B9600) || cfsetospeed(&mode, B115200)) return 105;
    mode.c_iflag |= IXON | IXOFF | ICRNL;
    mode.c_lflag |= ICANON | ECHO | ISIG;
    cfmakeraw(&mode);
    if ((mode.c_iflag & (IXON | IXOFF | ICRNL)) || (mode.c_lflag & (ICANON | ECHO | ISIG)) ||
        mode.c_cc[VMIN] != 1 || mode.c_cc[VTIME] || tcsetattr(slave, TCSADRAIN, &mode)) return 106;
    struct termios observed;
    if (tcgetattr(master, &observed) || cfgetispeed(&observed) != B9600 ||
        cfgetospeed(&observed) != B115200 || observed.c_lflag != mode.c_lflag) return 107;
    if (tcdrain(slave) || tcflush(slave, TCOFLUSH) || tcflush(slave, TCIFLUSH) != -1 || errno != ENOTSUP ||
        tcflow(slave, TCOOFF) != -1 || errno != ENOTSUP || tcflow(slave, 0) != -1 || errno != EINVAL ||
        tcsendbreak(slave, 0) != -1 || errno != ENOTSUP) return 108;

    int shell = shell_terminal(self, master, slave, reader, writer);
    if (shell) return shell;
    if (close(reader) || close(writer)) return 114;
    if (ioctl(slave, TIOCSCTTY) || tcgetsid(slave) != getsid(0) ||
        ioctl(master, TIOCGSID, &sid) || sid != getpid()) return 109;
    return close(slave) || close(master) ? 110 : 0;
}

static int compare_ints(const void *p, const void *q) {
    const int a = *(const int *)p, b = *(const int *)q;
    return (a > b) - (a < b);
}

struct sort_context { unsigned calls; int nested; };

static int compare_descending(void *arg, const void *a, const void *b) {
    struct sort_context *state = arg;
    if (++state->calls == 1) {
        int inner[] = {7, -4, 3};
        psort(inner, 3, sizeof *inner, compare_ints);
        state->nested = inner[0] == -4 && inner[1] == 3 && inner[2] == 7;
    }
    return compare_ints(b, a);
}

static int check_sort_callbacks(void) {
    int values[97];
    for (int i = 0; i < 97; ++i) values[i] = (37 * i) % 97;
    struct sort_context state = {0};
    psort_r(values, 97, sizeof *values, &state, compare_descending);
    if (!state.nested || state.calls < 2) return 91;
    for (int i = 0; i < 97; ++i) if (values[i] != 96 - i) return 92;
#ifdef __BLOCKS__
    unsigned *calls = &state.calls;
    *calls = 0;
    qsort_b(values, 97, sizeof *values, ^int(const void *a, const void *b) {
        ++*calls;
        return compare_ints(a, b);
    });
    if (*calls < 2) return 93;
    for (int i = 0; i < 97; ++i) if (values[i] != i) return 94;
#endif
    return 0;
}

static int check_zone_options(void) {
    malloc_zone_t *zone = malloc_default_zone();
    if (!zone || !malloc_get_zone_name(zone)) return 57;
    for (size_t size = 0; size <= 32; ++size) {
        unsigned char *p = malloc_zone_malloc_with_options(NULL, MALLOC_ZONE_MALLOC_DEFAULT_ALIGN,
                                                           size, MALLOC_ZONE_MALLOC_OPTION_CLEAR);
        if (!p || malloc_zone_from_ptr(p) != zone || malloc_size(p) < size) return 58;
        for (size_t i = 0; i < size; ++i) if (p[i]) return 59;
        memset(p, 0xab, size);
        free(p);
    }
    malloc_zone_malloc_options_t options = MALLOC_ZONE_MALLOC_OPTION_CLEAR | MALLOC_ZONE_MALLOC_OPTION_CANONICAL_TAG;
    unsigned char *aligned = malloc_type_zone_malloc_with_options(zone, 64, 128, 0x123456789abcdef0ULL, options);
    if (!aligned || (uintptr_t)aligned % 64 || malloc_size(aligned) < 128) return 60;
    for (size_t i = 0; i < 128; ++i) if (aligned[i]) return 61;
    malloc_zone_free(zone, aligned);
    if (malloc_zone_malloc_with_options(zone, 16, 23, MALLOC_ZONE_MALLOC_OPTION_NONE)) return 62;
    return 0;
}

static int file_limit(rlim_t expected) {
    struct rlimit files;
    return getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur == expected &&
           sysconf(_SC_OPEN_MAX) == (long)expected;
}

static int check_limits(char *self) {
    struct rlimit original;
    if (getrlimit(RLIMIT_NOFILE, &original) || original.rlim_cur <= 64) return 16;
    struct rlimit full = { original.rlim_max, original.rlim_max };
    if (setrlimit(RLIMIT_NOFILE, &full) || !file_limit(full.rlim_cur) ||
        sysconf(_SC_STREAM_MAX) != (long)full.rlim_cur || getdtablesize() <= 0) return 20;
    struct rlimit reduced = { 64, original.rlim_max };
    if (setrlimit(RLIMIT_NOFILE, &reduced) || getdtablesize() != 64) return 17;
    char *args[] = { self, "check-limit", NULL };
    pid_t pid = fork();
    if (!pid) {
        if (!file_limit(64)) _exit(1);
        reduced.rlim_cur = 48;
        if (setrlimit(RLIMIT_NOFILE, &reduced) || !file_limit(48)) _exit(2);
        execv(self, args);
        _exit(3);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) return 18;
    if (!file_limit(64) || setrlimit(RLIMIT_NOFILE, &original) || !file_limit(original.rlim_cur)) return 19;
    return 0;
}

static int subsystem_child(const char *name, const char *alternate) {
    struct stat expected, actual;
    if (getenv("subsystem_root_path") || stat(name, &actual) != -1 || errno != ENOENT ||
        stat(alternate, &expected) || stat_with_subsystem(name, &actual) ||
        expected.st_ino != actual.st_ino) return 70;
    if (open_with_subsystem(name, O_CREAT | O_WRONLY) != -1 || errno != EINVAL) return 71;
    // One oversized component, even though the entire path and each
    // subsystem-prefixed candidate fit in PATH_MAX.
    char path[PATH_MAX] = "/tmp/";
    memset(path + 5, 'x', NAME_MAX + 1);
    if (open_with_subsystem(path, O_RDWR) != -1 || errno != ENAMETOOLONG ||
        stat_with_subsystem(path, &actual) != -1 || errno != ENAMETOOLONG) return 77;
    // Here all components fit. Pad a missing primary name with separators
    // so only adding the subsystem prefix crosses the path limit.
    const char *leaf = strrchr(name, '/');
    if (!leaf || strlen(name) >= sizeof path) return 78;
    const size_t tail = strlen(leaf) + 1;
    memset(path, '/', sizeof path);
    memcpy(path, name, (size_t)(leaf - name));
    memcpy(path + sizeof path - tail, leaf, tail);
    if (stat(path, &actual) != -1 || errno != ENOENT ||
        open_with_subsystem(path, O_RDWR) != -1 || errno != ENAMETOOLONG ||
        stat_with_subsystem(path, &actual) != -1 || errno != ENAMETOOLONG) return 79;
    int fd = open_with_subsystem(name, O_WRONLY);
    if (fd < 0 || write(fd, "item", 4) != 4 || close(fd) || stat(alternate, &actual) || actual.st_size != 4)
        return 72;
    // The primary file shadows its alternate for both reads and metadata.
    fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || close(fd) || stat_with_subsystem(name, &actual) || actual.st_size) return 73;
    char byte;
    fd = open_with_subsystem(name, O_RDONLY);
    if (fd < 0 || read(fd, &byte, 1) != 0 || close(fd)) return 74;
    // Permission denial must not select the readable alternate.
    if (geteuid() && (chmod(name, 0) || open_with_subsystem(name, O_RDONLY) != -1 ||
                      errno != EACCES || chmod(name, 0600))) return 75;
    return unlink(name) ? 76 : 0;
}

static int check_subsystem(char *self) {
    char root[] = "/tmp/alchemy-sub-XXXXXX";
    char tmp[64], nested[96], name[64], alternate[112], roots[PATH_MAX + 1];
    posix_spawnattr_t attr = NULL;
    if (!mkdtemp(root)) return 63;
    snprintf(tmp, sizeof tmp, "%s/tmp", root);
    snprintf(nested, sizeof nested, "%s%s", root, root);
    snprintf(name, sizeof name, "%s/item", root);
    snprintf(alternate, sizeof alternate, "%s/item", nested);
    snprintf(roots, sizeof roots, "%s/missing:%s", root, root);
    int result = 64;
    if (mkdir(tmp, 0700) || mkdir(nested, 0700)) goto done;
    int fd = open(alternate, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0 || close(fd) || posix_spawnattr_init(&attr) ||
        posix_spawnattr_set_subsystem_root_path_np(&attr, roots)) goto done;
    // The attribute owns its copy. A failed replacement must leave it intact.
    result = 65;
    memset(roots, 'x', PATH_MAX);
    roots[PATH_MAX] = 0;
    if (posix_spawnattr_set_subsystem_root_path_np(&attr, roots) != ENAMETOOLONG) goto done;
    char *args[] = {self, "subsystem", name, alternate, NULL};
    char *empty[] = {NULL};
    pid_t pid;
    int status;
    result = 66;
    if (posix_spawn(&pid, self, NULL, &attr, args, empty) || waitpid(pid, &status, 0) != pid ||
        !WIFEXITED(status)) goto done;
    result = WEXITSTATUS(status);
    if (result) goto done;
    result = 67;
    if (posix_spawnattr_set_subsystem_root_path_np(&attr, NULL)) goto done;
    // An ordinary environment entry cannot reinstate the cleared attribute.
    snprintf(roots, sizeof roots, "subsystem_root_path=%s", root);
    char *env[] = {roots, NULL};
    args[3] = NULL;
    if (posix_spawn(&pid, self, NULL, &attr, args, env) || waitpid(pid, &status, 0) != pid ||
        !WIFEXITED(status) || WEXITSTATUS(status)) goto done;
    struct stat st;
    result = stat_with_subsystem(name, &st) == -1 && errno == ENOENT ? 0 : 68;
done:
    if (attr) posix_spawnattr_destroy(&attr);
    unlink(name);
    unlink(alternate);
    rmdir(nested);
    rmdir(tmp);
    rmdir(root);
    return result;
}

static volatile sig_atomic_t caught;
static void on_user(int sig) { caught = sig; }

static int check_exec_search(void) {
    char path[] = "./sdk-exec-XXXXXX";
    char *name = path + 2;
    char script[] = "test \"$#\" -eq 0 && exit 17\nexit \"$1\"\n";
    char *args[] = { "different-argv-zero", "23", NULL };
    char *empty[] = { NULL };
    char long_path[PATH_MAX + 1];
    memset(long_path, 'a', PATH_MAX);
    long_path[0] = '/';
    long_path[PATH_MAX] = 0;
    if (execvP(long_path, ".", args) != -1 || errno != ENAMETOOLONG) return 48;

    int fd = mkstemp(path);
    if (fd < 0) return 49;
    int result = 50;
    int written = write(fd, script, sizeof script - 1) == (ssize_t)(sizeof script - 1);
    if (close(fd) || !written || chmod(name, 0644)) goto cleanup;
    // A denied candidate wins over later missing entries in PATH.
    if (execvP(name, ".:./missing-sdk-directory", args) != -1 || errno != EACCES) goto cleanup;
    result = 51;
    if (chmod(name, 0755) || access(name, X_OK)) goto cleanup;
    // Only the PATH-searching exec family falls back to the guest shell.
    if (execv(name, args) != -1 || errno != ENOEXEC) goto cleanup;
    if (execle(name, (char *)NULL, environ) != -1 || errno != ENOEXEC) goto cleanup;
    pid_t pid;
    int spawn_error = posix_spawnp(&pid, path, NULL, NULL, args, environ);
    if (!spawn_error) waitpid(pid, NULL, 0);
    if (spawn_error != ENOEXEC) goto cleanup;
    for (int i = 0; i != 2; ++i) {
        result = 52 + i;
        pid = fork();
        if (!pid) {
            execvP(name, "./missing-sdk-directory:", i ? empty : args);
            _exit(1);
        }
        int status;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
            WEXITSTATUS(status) != (i ? 17 : 23)) goto cleanup;
    }
    // Neither a host image signature nor embedded NULs may reach /bin/sh.
    const char data[2][4] = { { 'M', 'Z', '!', '!' }, { 'a', 0, 'b', 'c' } };
    for (int i = 0; i != 2; ++i) {
        result = 55 + i;
        fd = open(name, O_WRONLY | O_TRUNC);
        if (fd < 0) goto cleanup;
        written = write(fd, data[i], 4) == 4;
        if (close(fd) || !written || chmod(name, 0755)) goto cleanup;
        if (execvP(name, ".", args) != -1 || errno != ENOEXEC) goto cleanup;
    }
    result = 0;
cleanup:
    return unlink(name) ? 54 : result;
}

static int spawn_chdir_error(const char *directory) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return -1;
    char *args[] = { "sh", "-c", ":", NULL };
    pid_t pid;
    int result = -1;
    if (!posix_spawn_file_actions_addchdir_np(&actions, directory)) {
        result = posix_spawn(&pid, "/bin/sh", &actions, NULL, args, environ);
        if (!result) waitpid(pid, NULL, 0);
    }
    return posix_spawn_file_actions_destroy(&actions) ? -1 : result;
}

static int partial_input(void *context, char *out, int count) {
    int *calls = context;
    if ((*calls)++ == 0 && count >= 5) { memcpy(out, "abcde", 5); return 5; }
    errno = EIO;
    return -1;
}

static int check_short_reads(void) {
    int calls = 0;
    char buf[6] = {0};
    FILE *stream = fropen(&calls, partial_input);
    if (!stream) return 43;
    errno = 0;
    if (fread(buf, 2, 3, stream) != 2 || errno != EIO || !ferror(stream) || feof(stream) ||
        calls != 2 || memcmp(buf, "abcde", 5)) return 44;
    clearerr(stream);
    return ferror(stream) || feof(stream) || fclose(stream) ? 45 : 0;
}

static int stdio_pipe_child(void) {
    if (fdopen(STDIN_FILENO, "r+") || errno != EINVAL ||
        fdopen(STDOUT_FILENO, "r") || errno != EINVAL) return 80;
    FILE *input = fdopen(STDIN_FILENO, "r");
    FILE *output = fdopen(STDOUT_FILENO, "w");
    char buffer[16];
    if (!input || !output || setvbuf(output, buffer, _IOFBF, sizeof buffer)) return 81;
    int first = fgetc(input);
    if (first != 'p' || ungetc('P', input) != 'P' ||
        fseek(input, 0, SEEK_CUR) == 0 || errno != ESPIPE) return 82;
    // Failed positioning must leave the pushed byte available on a pipe.
    if (fputc(fgetc(input), output) != 'P' || fputc(fgetc(input), output) != 'q' ||
        fclose(input) || fclose(output)) return 83;
    return fdopen(STDIN_FILENO, "r") || errno != EBADF ? 84 : 0;
}

static int check_stdio_pipes(char *self) {
    int input[2], output[2];
    posix_spawn_file_actions_t actions;
    if (pipe(input) || pipe(output) || write(input[1], "pq", 2) != 2 || close(input[1]) ||
        posix_spawn_file_actions_init(&actions) ||
        posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO) ||
        posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO) ||
        posix_spawn_file_actions_addclose(&actions, input[0]) ||
        posix_spawn_file_actions_addclose(&actions, output[0]) ||
        posix_spawn_file_actions_addclose(&actions, output[1])) return 85;
    char *args[] = {self, "stdio-pipes", NULL};
    pid_t pid;
    int status;
    if (posix_spawn(&pid, self, &actions, NULL, args, environ) ||
        posix_spawn_file_actions_destroy(&actions) || close(input[0]) || close(output[1]) ||
        waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 86;
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    char reply[2];
    return read(output[0], reply, 2) != 2 || memcmp(reply, "Pq", 2) || close(output[0]) ? 87 : 0;
}

static int fill_pipe_child(int writer, int report) {
    static char large[128 * 1024];
    memset(large, 'A', sizeof large);
    if (fcntl(writer, F_GETFL) != (O_WRONLY | O_NONBLOCK)) return 120;
    ssize_t sent = write(writer, large, sizeof large);
    if (sent < 2 * PIPE_BUF || sent >= (ssize_t)sizeof large) return 121;
    struct pollfd ready = {writer, POLLOUT, 0};
    if (poll(&ready, 1, 0) || write(writer, "!", 1) != -1 || errno != EAGAIN) return 122;
    return write(report, &sent, sizeof sent) == (ssize_t)sizeof sent ? 0 : 123;
}

static int check_pipe_capacity(char *self) {
    int data[2], report[2];
    if (pipe(data) || pipe(report) || fpathconf(data[1], _PC_PIPE_BUF) != PIPE_BUF) return 124;
    int alias = dup(data[1]);
    if (alias < 0 || fcntl(alias, F_SETFL, O_NONBLOCK) || fcntl(data[1], F_GETFL) != (O_WRONLY | O_NONBLOCK))
        return 125;
    // Let a child fill the pipe. Closing the only reader on timeout releases
    // even a regressed blocking write, without leaving a stuck child.
    char writer_fd[16], report_fd[16];
    snprintf(writer_fd, sizeof writer_fd, "%d", alias);
    snprintf(report_fd, sizeof report_fd, "%d", report[1]);
    char *args[] = {self, "fill-pipe", writer_fd, report_fd, NULL};
    posix_spawn_file_actions_t actions;
    pid_t pid;
    if (posix_spawn_file_actions_init(&actions) || posix_spawn_file_actions_addclose(&actions, data[0]) ||
        posix_spawn_file_actions_addclose(&actions, report[0]) || posix_spawn(&pid, self, &actions, NULL, args, environ) ||
        posix_spawn_file_actions_destroy(&actions) || close(report[1])) return 126;
    struct pollfd ready = {report[0], POLLIN, 0};
    ssize_t sent = 0;
    int reported = poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN) &&
        read(report[0], &sent, sizeof sent) == (ssize_t)sizeof sent;
    if (!reported) close(data[0]);
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 127;
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    if (!reported || close(report[0]) || fcntl(data[0], F_SETFL, O_NONBLOCK)) return 128;

    int kq = kqueue(), queued;
    struct kevent64_s change, event;
    EV_SET64(&change, alias, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
    if (kq < 0 || kevent64(kq, &change, 1, &event, 1, KEVENT_FLAG_IMMEDIATE, NULL) ||
        ioctl(data[0], FIONREAD, &queued) || queued != sent) return 129;
    char bytes[2 * PIPE_BUF] = {0};
    struct iovec vec[] = {{bytes, PIPE_BUF / 2}, {bytes + PIPE_BUF / 2, PIPE_BUF / 2}};
    ready.fd = data[1];
    ready.events = POLLOUT;
    if (read(data[0], bytes, PIPE_BUF - 1) != PIPE_BUF - 1 || poll(&ready, 1, 0) ||
        writev(alias, vec, 2) != -1 || errno != EAGAIN || ioctl(data[0], FIONREAD, &queued) ||
        queued != sent - (PIPE_BUF - 1)) return 130;
    // A larger request can use the same sub-PIPE_BUF space. Free one full
    // atomic write next and check both readiness interfaces before refilling.
    memset(bytes, 'B', sizeof bytes);
    if (write(data[1], bytes, sizeof bytes) != PIPE_BUF - 1 || read(data[0], bytes, PIPE_BUF) != PIPE_BUF ||
        poll(&ready, 1, 0) != 1 || !(ready.revents & POLLOUT) ||
        kevent64(kq, NULL, 0, &event, 1, KEVENT_FLAG_IMMEDIATE, NULL) != 1 ||
        event.filter != EVFILT_WRITE || event.data != PIPE_BUF) return 131;
    memset(bytes, 'C', sizeof bytes);
    if (writev(alias, vec, 2) != PIPE_BUF || poll(&ready, 1, 0) || close(kq)) return 132;
    for (ssize_t left = sent; left > 0;) {
        ssize_t n = read(data[0], bytes, sizeof bytes);
        if (n <= 0 || n > left) return 133;
        for (ssize_t i = 0; i < n; ++i, --left) {
            char expected = left <= PIPE_BUF ? 'C' : left < 2 * PIPE_BUF ? 'B' : 'A';
            if (bytes[i] != expected) return 134;
        }
    }
    sig_t previous = signal(SIGPIPE, SIG_IGN);
    if (previous == SIG_ERR || close(data[0]) || write(alias, "!", 1) != -1 || errno != EPIPE ||
        signal(SIGPIPE, previous) == SIG_ERR || close(alias) || close(data[1])) return 135;
    return 0;
}

static int check_ls(char *self) {
    char root[] = "/tmp/alchemy-ls-XXXXXX";
    if (access("/bin/ls", X_OK) || !mkdtemp(root)) return 137;
    const char *names[] = {"zdir", "adir", "two words", "alpha", ".hidden", "-dash", "adir/first", "zdir/last"};
    enum { paths = sizeof names / sizeof names[0] };
    char path[paths][96];
    for (int i = 0; i < paths; ++i) snprintf(path[i], sizeof path[i], "%s/%s", root, names[i]);
    char link[96];
    snprintf(link, sizeof link, "%s/adir/shortcut", root);
    int result = 138;
    if (mkdir(path[0], 0700) || mkdir(path[1], 0700)) goto cleanup;
    for (int i = 2; i < paths; ++i) {
        int fd = open(path[i], O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0 || close(fd)) goto cleanup;
    }

    // Replace a Mach-O child with ls and no operands. The working directory
    // and the pipe attached to stdout must survive exec.
    int output[2], status;
    posix_spawn_file_actions_t actions;
    result = 139;
    if (pipe(output) || posix_spawn_file_actions_init(&actions) ||
        posix_spawn_file_actions_addclose(&actions, output[0]) ||
        posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO) ||
        posix_spawn_file_actions_addclose(&actions, output[1])) goto cleanup;
    char *args[] = {self, "exec-ls", root, NULL};
    pid_t pid;
    int error = posix_spawn(&pid, self, &actions, NULL, args, environ);
    result = 140;
    if (posix_spawn_file_actions_destroy(&actions) || close(output[1]) || error ||
        waitpid(pid, &status, 0) != pid || status) goto cleanup;
    const char plain[] = "-dash\nadir\nalpha\ntwo words\nzdir\n";
    char actual[512];
    FILE *stream = fdopen(output[0], "r");
    result = 141;
    if (!stream) goto cleanup;
    size_t size = fread(actual, 1, sizeof actual, stream);
    if (fclose(stream) || size != sizeof plain - 1 || memcmp(actual, plain, size)) goto cleanup;

    result = 142;
    if (setenv("SDK_LS_DIR", root, 1)) goto cleanup;
    stream = popen("PATH=/usr/bin:/bin; export PATH; cd \"$SDK_LS_DIR\" && "
                   "ls -1Apr && ls -a adir && ls -dp -- zdir -dash && "
                   "ls -p zdir alpha adir && /bin/ls /System/Library/CoreServices && "
                   "! ls missing 2>&1 && ! ls -Z 2>/dev/null", "r");
    unsetenv("SDK_LS_DIR");
    if (!stream) goto cleanup;
    const char expected[] = "zdir/\ntwo words\nalpha\nadir/\n.hidden\n-dash\n"
                            ".\n..\nfirst\n-dash\nzdir/\n"
                            "alpha\n\nadir:\nfirst\n\nzdir:\nlast\n"
                            "SystemVersion.plist\nls: missing: No such file or directory\n";
    size = fread(actual, 1, sizeof actual, stream);
    result = 143;
    if (pclose(stream) || size != sizeof expected - 1 || memcmp(actual, expected, size)) goto cleanup;

    // The guest snapshot must classify the link itself. On hosts without
    // native symlinks a record outside an Alchemy root can be process-local.
    result = 146;
    if (symlink("../zdir", link)) goto cleanup;
    DIR *dir = opendir(path[1]);
    if (!dir) goto cleanup;
    int links = 0;
    for (struct dirent *entry; (entry = readdir(dir));)
        if (!strcmp(entry->d_name, "shortcut") && entry->d_type == DT_LNK) ++links;
    if (closedir(dir) || links != 1) goto cleanup;
    int alias = open(link, O_RDONLY | O_DIRECTORY);
    if (alias < 0) {
        if (errno != ENOENT) goto cleanup;
    } else {
        result = 147;
        if (close(alias) || setenv("SDK_LS_DIR", root, 1)) goto cleanup;
        stream = popen("cd \"$SDK_LS_DIR\" && /bin/ls -p adir && /bin/ls -Pp adir/shortcut", "r");
        unsetenv("SDK_LS_DIR");
        if (!stream) goto cleanup;
        const char linked[] = "first\nshortcut\nadir/shortcut\n";
        size = fread(actual, 1, sizeof actual, stream);
        if (pclose(stream) || size != sizeof linked - 1 || memcmp(actual, linked, size)) goto cleanup;
    }
    result = 0;
cleanup:
    unlink(link);
    for (int i = 2; i < paths; ++i) unlink(path[i]);
    rmdir(path[0]);
    rmdir(path[1]);
    rmdir(root);
    return result;
}

static int check_system_tools(char *self) {
    struct utsname host;
    if (uname(&host) || strcmp(host.sysname, "Darwin") || strcmp(host.machine, "arm64")) return 38;
    char kernel[256];
    size_t size = sizeof kernel;
    if (sysctlbyname("kern.version", kernel, &size, NULL, 0) || size != strlen(host.version) + 1 ||
        strcmp(kernel, host.version)) return 39;
    int mib[CTL_MAXNAME], maxfiles;
    size_t count = CTL_MAXNAME;
    if (sysctlnametomib("kern.maxfilesperproc", mib, &count) || count != 2 ||
        mib[0] != CTL_KERN || mib[1] != KERN_MAXFILESPERPROC) return 40;
    size = sizeof maxfiles;
    if (sysctl(mib, 2, &maxfiles, &size, NULL, 0) || size != sizeof maxfiles || maxfiles <= 0) return 41;
    errno = 0;
    if (sysctl(mib, 2, NULL, NULL, &maxfiles, sizeof maxfiles) != -1 || errno != EPERM) return 42;
    // The paths and output formats are consumed by CMake's Darwin probes.
    if (access("/usr/bin/uname", X_OK) || access("/usr/bin/sw_vers", X_OK) ||
        access("/usr/sbin/sysctl", X_OK) || access("/usr/bin/vm_stat", X_OK)) return 34;
    FILE *stream = popen("PATH=/usr/bin:/bin:/usr/sbin; export PATH; "
                         "uname && uname -m -srp && sw_vers -productVersion && "
                         "sysctl -q hw.optional.arm64 && sysctl -n kern.osrelease hw.pagesize && "
                         "vm_stat | grep 'page size'", "r");
    if (!stream) return 35;
    // A later popen shell excludes the earlier command's descriptor, even
    // without FD_CLOEXEC, and inherits a separate dup of the same pipe.
    const int fd = fileno(stream);
    const int alias = dup(fd);
    char command[96];
    if (fd < 3 || alias < 3 || fcntl(fd, F_GETFD) != 0 || setenv("SDK_STDIO_SELF", self, 1) ||
        snprintf(command, sizeof command, "exec \"$SDK_STDIO_SELF\" check-popen-fd %d %d", fd, alias) < 0) return 88;
    FILE *probe = popen(command, "r");
    if (unsetenv("SDK_STDIO_SELF") || close(alias) || !probe || pclose(probe)) return 89;
    const char expected[] = "Darwin\nDarwin 23.0.0 arm64 arm\n14.0\nhw.optional.arm64: 1\n23.0.0\n16384\n"
                            "Mach Virtual Memory Statistics: (page size of 16384 bytes)\n";
    char actual[sizeof expected];
    size = fread(actual, 1, sizeof actual, stream);
    int end = feof(stream) && !ferror(stream);
    if (pclose(stream) || !end || size != sizeof expected - 1 || memcmp(actual, expected, size)) return 36;
    if (system("! /usr/sbin/sysctl -q kern.nonexistent && "
               "! /usr/sbin/sysctl -q kern.hostname=changed && "
               "! uname -Z 2>/dev/null && ! sw_vers -unknown 2>/dev/null")) return 37;
    return 0;
}

static int check_shell(void) {
    if (system("echo discarded >/dev/null && exec 8</dev/null && ! read -r reply <&8")) return 128;
    // spawnp passes an argv vector. A literal semicolon and dollar sign must
    // not turn it into a second shell command or a parameter expansion.
    int data[2], status;
    posix_spawn_file_actions_t actions;
    if (pipe(data) || posix_spawn_file_actions_init(&actions) ||
        posix_spawn_file_actions_addclose(&actions, data[0]) ||
        posix_spawn_file_actions_adddup2(&actions, data[1], STDOUT_FILENO) ||
        posix_spawn_file_actions_addclose(&actions, data[1])) return 21;
    char *args[] = { "echo", "-n", "$X; echo bogus", "two words", NULL };
    pid_t pid;
    int error = posix_spawnp(&pid, "echo", &actions, NULL, args, NULL);
    if (posix_spawn_file_actions_destroy(&actions) || close(data[1]) || error ||
        waitpid(pid, &status, 0) != pid || status) return 22;
    const char expected[] = "$X; echo bogus two words";
    char actual[sizeof expected];
    if (read(data[0], actual, sizeof actual) != sizeof expected - 1 ||
        memcmp(actual, expected, sizeof expected - 1) || close(data[0])) return 23;

    if (system("n=4; [ \"$n\" -gt 3 ] || { exit 7; }; "
               "false || { n=9; { test -z '' && test \"$n\" -eq 9; } || exit 4; }; "
               "[ \"$n\" = 9 ] && exit 3") != (3 << 8)) return 24;
    if (system("[ x = x 2>/dev/null") != (2 << 8)) return 25;
    status = system("kill -TERM $$");
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) return 26;
    status = system("kill -9 $$");
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) return 46;
    if (system("exit 9") != (9 << 8) || system("exit 137") != (137 << 8)) return 47;
    if (system("kill -0 2147483647 2>/dev/null") != (1 << 8)) return 27;

    // A final incomplete line sets the variable but gives read a nonzero
    // status. The parent should see its blocked signal pending after pclose.
    sigset_t set = 0, pending = 0;
    if (signal(SIGUSR2, on_user) == SIG_ERR || sigaddset(&set, SIGUSR2) ||
        sigprocmask(SIG_BLOCK, &set, NULL)) return 28;
    FILE *stream = popen("read -r first rest && [ \"$first\" = alpha ] && [ \"$rest\" = 'two words' ] || exit 3; "
                         "read -r part && exit 4; [ \"$part\" = partial ] && kill -s USR2 \"$PPID\"", "w");
    if (!stream || fputs("alpha two words\npartial", stream) < 0 || pclose(stream)) return 29;
    if (caught || sigpending(&pending) || !sigismember(&pending, SIGUSR2) ||
        sigprocmask(SIG_UNBLOCK, &set, NULL) || caught != SIGUSR2) return 30;
    if (system("x=outer; echo inner | { read x; [ \"$x\" = inner ]; } && [ \"$x\" = outer ]")) return 31;
    return 0;
}

static int check_suspended_spawn(char *self) {
    posix_spawnattr_t attr;
    int channel[2];
    if (posix_spawnattr_init(&attr) || posix_spawnattr_setflags(&attr, POSIX_SPAWN_START_SUSPENDED) ||
        pipe(channel)) return 146;
    char reader[16];
    snprintf(reader, sizeof reader, "%d", channel[0]);
    char *args[] = {self, "spawn-stopped", reader, NULL};
    pid_t pid = -1;
    if (posix_spawn(&pid, self, NULL, &attr, args, environ) || pid <= 0) return 147;
    close(channel[0]);
    siginfo_t info = {0};
    int status;
    // The initial stop must already be observable without sleeping or
    // polling. WNOWAIT leaves it for a second, consuming observation.
    if (waitid(P_PID, pid, &info, WSTOPPED | WNOHANG | WNOWAIT) ||
        info.si_pid != pid || info.si_code != CLD_STOPPED || info.si_status != SIGSTOP ||
        waitpid(pid, &status, WUNTRACED | WNOHANG) != pid || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGSTOP || waitpid(pid, &status, WUNTRACED | WNOHANG) != 0 ||
        kill(pid, SIGCONT) || waitpid(pid, &status, WCONTINUED | WNOHANG) != pid ||
        !WIFCONTINUED(status) || write(channel[1], "g", 1) != 1) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return 148;
    }
    close(channel[1]);
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 47) return 149;

    // A built-in can be resumed immediately, even before its first poll.
    char *sleep_args[] = {"/bin/sleep", "0.001", NULL};
    if (posix_spawnp(&pid, sleep_args[0], NULL, &attr, sleep_args, NULL) || kill(pid, SIGCONT) ||
        waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) return 150;
    if (posix_spawn(&pid, sleep_args[0], NULL, &attr, sleep_args, environ) ||
        kill(pid, SIGKILL) || waitpid(pid, &status, 0) != pid ||
        !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) return 151;
    return posix_spawnattr_destroy(&attr) ? 152 : 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "exec-ls")) {
        if (chdir(argv[2])) return 144;
        execl("/bin/ls", "ls", (char *)NULL);
        return 145;
    }
    if (argc == 3 && !strcmp(argv[1], "spawn-stopped")) {
        char command = 0;
        return read(atoi(argv[2]), &command, 1) == 1 && command == 'g' ? 47 : 48;
    }
    if (argc == 2 && !strcmp(argv[1], "check-shell-pty")) return shell_terminal_child();
    if (argc == 4 && !strcmp(argv[1], "check-popen-fd"))
        return fcntl(atoi(argv[2]), F_GETFD) == -1 && errno == EBADF && fcntl(atoi(argv[3]), F_GETFD) == 0 ? 0 : 90;
    if (argc == 2 && !strcmp(argv[1], "check-limit")) return file_limit(48) ? 0 : 4;
    if (argc == 2 && !strcmp(argv[1], "stdio-pipes")) return stdio_pipe_child();
    if (argc == 4 && !strcmp(argv[1], "fill-pipe")) return fill_pipe_child(atoi(argv[2]), atoi(argv[3]));
    if (argc == 4 && !strcmp(argv[1], "subsystem")) return subsystem_child(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "subsystem")) {
        struct stat st;
        return getenv("subsystem_root_path") && stat_with_subsystem(argv[2], &st) == -1 && errno == ENOENT ? 0 : 69;
    }
    int limits = check_limits(argv[0]);
    if (limits) return limits;
    int subsystem = check_subsystem(argv[0]);
    if (subsystem) return subsystem;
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
    int shell = check_shell();
    if (shell) return shell;
    if (spawn_chdir_error(argv[0]) != ENOTDIR) return 32;
    if (spawn_chdir_error("./missing-alchemy-sdk-directory") != ENOENT) return 33;
    int read_status = check_short_reads();
    if (read_status) return read_status;
    int pipes = check_stdio_pipes(argv[0]);
    if (pipes) return pipes;
    pipes = check_pipe_capacity(argv[0]);
    if (pipes) return pipes;
    int tools = check_system_tools(argv[0]);
    if (tools) return tools;
    tools = check_ls(argv[0]);
    if (tools) return tools;
    int search = check_exec_search();
    if (search) return search;
    int zones = check_zone_options();
    if (zones) return zones;
    int sorts = check_sort_callbacks();
    if (sorts) return sorts;
    int terminal = check_terminal(argv[0]);
    if (terminal) return terminal;
    int suspended = check_suspended_spawn(argv[0]);
    if (suspended) return suspended;
    puts("SDK POSIX passed");
    return 0;
}
