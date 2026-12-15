#include <dirent.h>
#include <dirstat.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <libgen.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

_Static_assert(offsetof(struct dirent, d_name) == 21 && sizeof(struct dirent) == 1048, "Darwin dirent ABI");
_Static_assert(offsetof(struct dirstat, descendants) == 8 && sizeof(struct dirstat) == 16 &&
               DIRSTAT_FAST_ONLY == 1 && DIRSTAT_FORCE_FALLBACK == 2, "Darwin directory statistics ABI");
_Static_assert(offsetof(FTSENT, fts_info) == 88 && offsetof(FTSENT, fts_name) == 104 &&
               sizeof(FTSENT) == 112 && sizeof(FTS) == 72, "Darwin FTS ABI");

static int check_temporary_flags(void) {
    char path[] = "/tmp/alchemy-flags-XXXXXX.tmp", bytes[2];
    if (mkostemp(path, O_CREAT) != -1 || errno != EINVAL ||
        mkostemps(path, -1, 0) != -1 || errno != EINVAL ||
        strcmp(path, "/tmp/alchemy-flags-XXXXXX.tmp")) return 102;

    int fd = mkostemps(path, 4, O_APPEND | O_CLOEXEC | O_EXLOCK);
    if (fd < 0) return 103;
    int result = 0;
    if (strcmp(path + sizeof path - 5, ".tmp") || fcntl(fd, F_GETFD) != FD_CLOEXEC ||
        fcntl(fd, F_GETFL) != (O_RDWR | O_APPEND)) result = 104;
    if (write(fd, "a", 1) != 1 || lseek(fd, 0, SEEK_SET) != 0 || write(fd, "b", 1) != 1 ||
        pread(fd, bytes, 2, 0) != 2 || memcmp(bytes, "ab", 2)) result = 105;
    int second = open(path, O_RDONLY | O_SHLOCK | O_NONBLOCK);
    if (second != -1 || errno != EWOULDBLOCK) result = 106;
    if (second >= 0) close(second);
    if (close(fd) || unlink(path)) return 107;
    return result;
}

static int check_descriptor_attributes(int file, const char *moved, const char *replacement) {
    const char key[] = "org.alchemy.renamed";
    char names[512], bytes[8];
    if (setxattr(moved, key, "old", 3, 0, XATTR_CREATE) ||
        fgetxattr(file, key, bytes, sizeof bytes, 0, 0) != 3 || memcmp(bytes, "old", 3)) return 137;
    const ssize_t length = flistxattr(file, names, sizeof names, 0);
    int found = 0;
    for (ssize_t at = 0; at < length; ) {
        const char *end = memchr(names + at, 0, (size_t)(length - at));
        if (!end) return 138;
        if (!strcmp(names + at, key)) found = 1;
        at = end - names + 1;
    }
    if (!found) return 138;
    if (setxattr(replacement, key, "keep", 4, 0, XATTR_CREATE) ||
        fsetxattr(file, key, "new", 3, 0, XATTR_REPLACE) ||
        getxattr(moved, key, bytes, sizeof bytes, 0, 0) != 3 || memcmp(bytes, "new", 3)) return 139;
    if (fremovexattr(file, key, 0) || getxattr(moved, key, NULL, 0, 0, 0) != -1 || errno != ENOATTR ||
        getxattr(replacement, key, bytes, sizeof bytes, 0, 0) != 4 || memcmp(bytes, "keep", 4)) return 140;
    struct stat status;
    if (fchflags(file, UF_NODUMP) || fchmod(file, 0710) ||
        fstat(file, &status) || !(status.st_flags & UF_NODUMP) || (status.st_mode & 0777) != 0710 ||
        stat(moved, &status) || !(status.st_flags & UF_NODUMP) || (status.st_mode & 0777) != 0710 ||
        stat(replacement, &status) || (status.st_flags & UF_NODUMP) || (status.st_mode & S_IXUSR)) return 141;
    return 0;
}

static int check_immutable_directory(const char *root, int parent) {
    char name[PATH_MAX], moved[PATH_MAX], item[PATH_MAX], alias[PATH_MAX];
    snprintf(name, sizeof name, "%s/locked", root);
    snprintf(moved, sizeof moved, "%s/moved", root);
    snprintf(item, sizeof item, "%s/locked/new", root);
    snprintf(alias, sizeof alias, "%s/locked/alias", root);
    if (mkdirat(parent, "locked", 0700)) return 146;
    int dir = open(name, O_RDONLY | O_DIRECTORY);
    int file = -1, result = 147;
    struct stat status;
    const unsigned flags = UF_NODUMP | UF_IMMUTABLE;
    if (dir < 0 || chflags(name, flags) || fstat(dir, &status) || status.st_flags != flags) goto done;
    result = 148;
    if (open(item, O_CREAT | O_RDWR, 0600) != -1 || errno != EPERM ||
        openat(dir, "new", O_CREAT | O_EXCL | O_RDWR, 0600) != -1 || errno != EPERM ||
        stat(item, &status) != -1 || errno != ENOENT ||
        mkdirat(dir, "new", 0700) != -1 || errno != EPERM ||
        symlinkat("other", dir, "new") != -1 || errno != EPERM ||
        rename(name, moved) != -1 || errno != EPERM ||
        rmdir(name) != -1 || errno != EPERM) goto done;
    result = 149;
    if (fchmod(dir, 0777) != -1 || errno != EPERM || utimes(name, NULL) != -1 || errno != EPERM ||
        fchflags(dir, UF_APPEND) != -1 || errno != ENOTSUP ||
        lstat(name, &status) || status.st_flags != flags || fchflags(dir, 0)) goto done;
    file = open(item, O_CREAT | O_RDWR, 0600);
    if (file < 0 || fchflags(file, UF_IMMUTABLE) != -1 || errno != ENOTSUP || close(file)) goto done;
    file = -1;
    result = 150;
    // The directory owns names. An existing child has its own data and flags.
    if (lchflags(name, UF_IMMUTABLE) || unlinkat(dir, "new", 0) != -1 || errno != EPERM ||
        linkat(dir, "new", dir, "alias", 0) != -1 || errno != EPERM ||
        copyfile(item, alias, NULL, COPYFILE_DATA) != -1 || errno != EPERM ||
        openat(dir, "new", O_CREAT | O_EXCL | O_RDWR, 0600) != -1 || errno != EEXIST) goto done;
    file = openat(dir, "new", O_CREAT | O_RDWR, 0600);
    if (file < 0 || write(file, "x", 1) != 1 || close(file)) goto done;
    file = -1;
    result = 151;
    if (chflags(name, 0) || unlink(item) || rename(name, moved) || mkdir(name, 0700)) goto done;
    // A stale path-backed descriptor must never mark the replacement.
    if (fchflags(dir, UF_IMMUTABLE) != -1 || errno != ENOENT ||
        stat(name, &status) || (status.st_flags & UF_IMMUTABLE)) goto done;
    result = 0;
done:
    if (file >= 0) close(file);
    if (dir >= 0) close(dir);
    chflags(name, 0);
    chflags(moved, 0);
    unlink(item);
    unlink(alias);
    rmdir(item);
    rmdir(name);
    rmdir(moved);
    return result;
}

static int check_descriptor_times(void) {
    char name[] = "/tmp/alchemy-stamp-XXXXXX", moved[] = "/tmp/alchemy-moved-XXXXXX";
    int file = mkstemp(name), target = mkstemp(moved), replacement = -1;
    int own_name = file >= 0, own_moved = target >= 0;
    int result = 132;
    struct stat status;
    if (file < 0 || target < 0) goto done;
    close(target);
    target = -1;
    close(file);
    file = open(name, O_RDONLY);
    if (file < 0 || rename(name, moved)) goto done;
    replacement = open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    own_name = replacement >= 0;
    const struct timespec fixed[2] = {{0, UTIME_OMIT}, {1500000000, 123456700}};
    if (replacement < 0 || utimensat(AT_FDCWD, name, fixed, 0)) goto done;
    result = 133;
    const struct timeval micros[2] = {{1400000000, 0}, {1400000001, 123456}};
    if (futimes(file, micros) || fstat(file, &status) || status.st_mtime != 1400000001 ||
        status.st_mtimespec.tv_nsec != 123456000) goto done;
    result = 134;
    struct timespec nanos[2] = {{0, UTIME_OMIT}, {1600000000, 987654300}};
    if (futimens(file, nanos) || stat(moved, &status) || status.st_mtime != 1600000000 ||
        status.st_mtimespec.tv_nsec != 987654300 || fstat(replacement, &status) ||
        status.st_mtime != 1500000000 || status.st_mtimespec.tv_nsec != 123456700) goto done;
    result = 135;
    nanos[1].tv_nsec = 1000000000;
    if (futimens(file, nanos) != -1 || errno != EINVAL ||
        fstat(file, &status) || status.st_mtime != 1600000000) goto done;
    nanos[1] = (struct timespec){-9223372037LL, 145224191};
    if (futimens(file, nanos) != -1 || errno != EINVAL) goto done;
    nanos[1] = (struct timespec){9223372036LL, 854775808};
    if (futimens(file, nanos) != -1 || errno != EINVAL ||
        fstat(file, &status) || status.st_mtime != 1600000000) goto done;
    result = 136;
    if (chflags(name, UF_NODUMP) || fstat(replacement, &status) || !(status.st_flags & UF_NODUMP) ||
        fchflags(replacement, 0) || stat(name, &status) || (status.st_flags & UF_NODUMP) ||
        lchflags(name, 0) || lutimes(name, micros)) goto done;
    result = check_descriptor_attributes(file, moved, name);
done:
    if (file >= 0) close(file);
    if (target >= 0) close(target);
    if (replacement >= 0) close(replacement);
    if (own_name) unlink(name);
    if (own_moved) unlink(moved);
    return result;
}

static int check_copy(void) {
    char source[] = "/tmp/alchemy-src-XXXXXX", target[] = "/tmp/alchemy-dst-XXXXXX";
    int from = mkstemp(source), to = mkstemp(target), result = 40;
    copyfile_state_t state = copyfile_state_alloc();
    const char key[] = "org.alchemy.copy", value[] = { 'a', 0, 'b' };
    const struct timeval times[] = {{1234567800, 0}, {1234567890, 0}};
    struct stat status;
    off_t copied = -1;
    char bytes[8];
    if (from < 0 || to < 0 || !state || write(from, "new", 3) != 3 || write(to, "original", 8) != 8 ||
        fsetxattr(from, key, value, sizeof value, 0, XATTR_CREATE) || utimes(source, times)) goto done;
    result = 41;
    if (fcopyfile(from, to, state, COPYFILE_EXCL | COPYFILE_DATA) != -1 || errno != EINVAL ||
        fcopyfile(from, to, state, COPYFILE_METADATA)) goto done;
    result = 42;
    if (copyfile_state_get(state, COPYFILE_STATE_COPIED, &copied) || copied ||
        pread(to, bytes, 8, 0) != 8 || memcmp(bytes, "original", 8) ||
        fgetxattr(to, key, bytes, sizeof bytes, 0, 0) != sizeof value || memcmp(bytes, value, sizeof value) ||
        fstat(to, &status) || status.st_mtime != times[1].tv_sec) goto done;
    result = 43;
    if (fremovexattr(to, key, 0) || fchmod(from, 0400) || fstat(from, &status) ||
        (status.st_mode & 0777) != 0400 || fcopyfile(from, to, state, COPYFILE_ALL)) goto done;
    result = 44;
    if (copyfile_state_get(state, COPYFILE_STATE_COPIED, &copied) || copied != 3 ||
        pread(to, bytes, sizeof bytes, 0) != 3 || memcmp(bytes, "new", 3) ||
        fgetxattr(to, key, bytes, sizeof bytes, 0, 0) != sizeof value || memcmp(bytes, value, sizeof value) ||
        fstat(to, &status) || status.st_mtime != times[1].tv_sec || (status.st_mode & S_IWUSR)) goto done;
    result = 0;
done:
    if (state) copyfile_state_free(state);
    if (from >= 0) { fchmod(from, 0600); close(from); unlink(source); }
    if (to >= 0) { fchmod(to, 0600); close(to); unlink(target); }
    return result;
}

static int check_stream(DIR *stream) {
    struct dirent copy, *entry;
    if (!(entry = readdir(stream)) || entry->d_type != DT_DIR || strcmp(entry->d_name, ".")) return 4;
    long parent = telldir(stream);
    if (readdir_r(stream, &copy, &entry) || entry != &copy || copy.d_type != DT_DIR ||
        copy.d_namlen != 2 || strcmp(copy.d_name, "..")) return 5;
    long item = telldir(stream);
    if (!(entry = readdir(stream)) || entry->d_type != DT_REG || strcmp(entry->d_name, "item")) return 6;
    long end = telldir(stream);
    if (readdir_r(stream, &copy, &entry) || entry) return 7;
    seekdir(stream, parent);
    if (telldir(stream) != parent || !(entry = readdir(stream)) || strcmp(entry->d_name, "..") ||
        telldir(stream) != item) return 8;
    rewinddir(stream);
    if (!(entry = readdir(stream)) || strcmp(entry->d_name, ".")) return 9;
    seekdir(stream, end);
    return telldir(stream) == end && !readdir(stream) ? 0 : 10;
}

static int by_name(const FTSENT **a, const FTSENT **b) {
    return strcmp((*a)->fts_name, (*b)->fts_name);
}

static int in_directory(const char *expected) {
    char current[PATH_MAX];
    if (!getcwd(current, sizeof current)) {
        fprintf(stderr, "getcwd failed with errno %d\n", errno);
        return 0;
    }
    if (!strcmp(current, expected)) return 1;
    fprintf(stderr, "expected cwd '%s', got '%s'\n", expected, current);
    return 0;
}

static int check_walk_cwd(void) {
    char start[PATH_MAX], level[PATH_MAX], nested[PATH_MAX];
    if (!getcwd(start, sizeof start) || !realpath("level", level) || !realpath("level/child", nested)) return 50;
    char *roots[] = {"level", NULL};
    FTS *tree = fts_open(roots, FTS_PHYSICAL, NULL);
    if (!tree || !fts_read(tree)) return 51;
    FTSENT *child = fts_read(tree);
    if (!child) return 89;
    if (strcmp(child->fts_accpath, "child")) {
        fprintf(stderr, "expected child, got '%s' (fts_info %d, errno %d)\n",
                child->fts_accpath, child->fts_info, child->fts_errno);
        return 90;
    }
    if (!in_directory(level)) return 52;
    // Closing a second physical walk early restores the outer walk's cwd.
    char *inner_roots[] = {"child", NULL};
    FTS *inner = fts_open(inner_roots, FTS_PHYSICAL, NULL);
    if (!inner || !fts_read(inner) || !fts_read(inner) || !in_directory(nested) ||
        fts_close(inner) || !in_directory(level)) return 86;
    if (fts_close(tree) || !in_directory(start)) return 53;

    tree = fts_open(roots, FTS_PHYSICAL, NULL);
    FTSENT *root = tree ? fts_read(tree) : NULL;
    if (!root || !(child = fts_read(tree)) || fts_set(tree, child, FTS_SKIP) ||
        fts_read(tree) != child || child->fts_info != FTS_DP || !in_directory(level)) return 54;
    // FTS_AGAIN on a post-order visit repeats the whole subtree.
    child->fts_number = 77;
    if (fts_set(tree, child, FTS_AGAIN) || fts_read(tree) != child || child->fts_info != FTS_D ||
        child->fts_number != 77 || !in_directory(level)) return 61;
    FTSENT *item = fts_read(tree);
    if (!item || item->fts_info != FTS_F || strcmp(item->fts_accpath, "item") || !in_directory(nested) ||
        fts_read(tree) != child || child->fts_info != FTS_DP || !in_directory(level) ||
        fts_read(tree) != root || root->fts_info != FTS_DP || !in_directory(start) ||
        fts_read(tree) || errno || fts_close(tree)) return 62;

    tree = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (!tree) return 55;
    while ((child = fts_read(tree))) {
        if (strcmp(child->fts_accpath, child->fts_path) || !in_directory(start)) return 56;
    }
    if (fts_close(tree) || !in_directory(start)) return 57;

    // Let a directory disappear after pre-order, then close during descent.
    if (mkdir("level/child/gone", 0700)) return 58;
    tree = fts_open(roots, FTS_PHYSICAL, by_name);
    if (!tree || !fts_read(tree) || !fts_read(tree) || !(child = fts_read(tree)) ||
        strcmp(child->fts_accpath, "gone") || !in_directory(nested) || rmdir("gone")) return 59;
    if (fts_read(tree) != child || child->fts_info != FTS_DNR || child->fts_errno != ENOENT ||
        fts_close(tree) || !in_directory(start)) return 60;
    return 0;
}

static int check_walk_links(void) {
    char start[PATH_MAX], nested[PATH_MAX];
    if (!getcwd(start, sizeof start) || !realpath("level/child", nested) ||
        symlink("child", "level/link") || symlink("absent", "level/missing") ||
        symlink("..", "level/child/up")) return 63;
    char occupied[] = "level/missing";
    if (mktemp(occupied) || errno != EEXIST || mkstemp(occupied) != -1 || errno != EEXIST ||
        mkdtemp(occupied) || errno != EEXIST) return 108;
    char *roots[] = {"level", NULL};
    FTS *tree = fts_open(roots, FTS_PHYSICAL, by_name);
    FTSENT *root = tree ? fts_read(tree) : NULL;
    FTSENT *dir = root ? fts_children(tree, 0) : NULL;
    FTSENT *link = dir ? dir->fts_link : NULL;
    FTSENT *missing = link ? link->fts_link : NULL;
    if (!missing || missing->fts_link || strcmp(dir->fts_name, "child") || strcmp(link->fts_name, "link") ||
        strcmp(missing->fts_name, "missing") || link->fts_info != FTS_SL || missing->fts_info != FTS_SL ||
        fts_set(tree, dir, FTS_SKIP) || fts_set(tree, link, FTS_FOLLOW) || fts_set(tree, missing, FTS_FOLLOW) ||
        !in_directory(start)) return 64;
    // fts_children instructions apply before the first visit. The access
    // path is relative to the resolved cwd, while fts_path keeps the link.
    if (fts_read(tree) != link || link->fts_info != FTS_D || !S_ISDIR(link->fts_statp->st_mode)) return 65;
    FTSENT *item = fts_read(tree);
    if (!item || strcmp(item->fts_path, "level/link/item") || item->fts_info != FTS_F ||
        !in_directory(nested) || access(item->fts_accpath, F_OK)) return 66;
    FTSENT *up = fts_read(tree);
    if (!up || up->fts_info != FTS_SL || fts_set(tree, up, FTS_FOLLOW) ||
        fts_read(tree) != up || up->fts_info != FTS_DC || up->fts_cycle != root) return 67;
    if (fts_read(tree) != link || link->fts_info != FTS_DP ||
        fts_read(tree) != missing || missing->fts_info != FTS_SLNONE || !S_ISLNK(missing->fts_statp->st_mode) ||
        fts_read(tree) != root || root->fts_info != FTS_DP || fts_read(tree) || errno ||
        fts_close(tree) || !in_directory(start)) return 68;

    tree = fts_open(roots, FTS_LOGICAL | FTS_NOSTAT_TYPE, by_name);
    if (!tree) return 69;
    int files = 0, cycles = 0, dangling = 0;
    FTSENT *entry;
    while ((entry = fts_read(tree))) {
        if (entry->fts_statp || !in_directory(start) || entry->fts_level > 2) return 70;
        if (entry->fts_info == FTS_F) ++files;
        if (entry->fts_info == FTS_DC) ++cycles;
        if (entry->fts_info == FTS_SLNONE) ++dangling;
    }
    if (errno || fts_close(tree) || files != 2 || cycles != 2 || dangling != 1) return 71;
    if (unlink("level/child/up") || unlink("level/missing") || unlink("level/link")) return 72;
    return 0;
}

static int check_links_at(void) {
    int fd = open("level", O_RDONLY | O_DIRECTORY);
    if (fd < 0 || mkdirat(fd, "links", 0700) ||
        symlinkat("../child", fd, "links/dir") || symlinkat("absent", fd, "links/missing")) return 73;
    struct stat status;
    char target[9] = {0};
    if (fstatat(fd, "links/dir", &status, AT_SYMLINK_NOFOLLOW) || !S_ISLNK(status.st_mode) ||
        readlinkat(fd, "links/dir", target, sizeof target) != 8 || strcmp(target, "../child")) return 74;
    if (faccessat(fd, "links/missing", F_OK, AT_SYMLINK_NOFOLLOW)) return 75;
    if (faccessat(fd, "links/missing", F_OK, 0) != -1 || errno != ENOENT) return 94;
    if (access("level/links/missing", F_OK) != -1 || errno != ENOENT) return 95;
    if (faccessat(fd, "links/missing", 8, AT_SYMLINK_NOFOLLOW | AT_EACCESS) != -1 || errno != EINVAL ||
        symlinkat("", fd, "links/empty") != -1 || errno != ENOENT) return 84;
    if (openat(fd, "links/missing", O_RDONLY | O_NOFOLLOW) != -1 || errno != ELOOP) return 87;
    if (openat(fd, "links/missing", O_WRONLY | O_CREAT | O_EXCL, 0600) != -1 || errno != EEXIST) return 96;
    if (mkdirat(fd, "links/missing", 0700) != -1 || errno != EEXIST) return 97;
    if (mkdir("level/links/missing", 0700) != -1 || errno != EEXIST) return 98;
    if (fstatat(fd, "links/missing", &status, AT_SYMLINK_NOFOLLOW) || !S_ISLNK(status.st_mode) ||
        fstatat(fd, "links/absent", &status, 0) != -1 || errno != ENOENT) return 99;
    if (unlinkat(fd, "links/dir", AT_REMOVEDIR) != -1 || errno != ENOTDIR) return 76;
    if (rmdir("level/links/dir") != -1 || errno != ENOTDIR) return 100;
    if (unlinkat(fd, "links/dir", 0) || access("level/child/item", F_OK)) return 77;
    if (unlinkat(fd, "links", AT_REMOVEDIR) != -1 || errno != ENOTEMPTY) return 101;
    if (fstatat(fd, "", &status, 0) != -1 || errno != ENOENT ||
        openat(fd, "", O_RDONLY) != -1 || errno != ENOENT) return 85;
    if (unlinkat(fd, "links/missing", 0) || unlinkat(fd, "links", AT_REMOVEDIR) || close(fd)) return 78;
    return 0;
}

static int check_dirstat(void) {
    struct dirstat result, sub = {0}, expected = {0};
    struct { struct dirstat value; uint64_t guard; } extended = {{0, 0}, 123};
    struct stat item, back;
    char data[4096] = {1};
    int fd = open("level", O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 109;
    int file = openat(fd, "child/item", O_WRONLY);
    if (file < 0 || write(file, data, sizeof data) != (ssize_t)sizeof data || close(file) ||
        linkat(fd, "child/item", fd, "second", 0) || symlinkat("..", fd, "child/back") ||
        fstatat(fd, "child/item", &item, 0) || fstatat(fd, "child/back", &back, AT_SYMLINK_NOFOLLOW)) return 110;

    // Both names count, but only one allocation. The child directory counts
    // too, and its link back to the parent must not cause another traversal.
    if (dirstat_np("level", 0, &result, sizeof result) || result.descendants != 4 ||
        result.total_size != (item.st_blocks + back.st_blocks) * 512) return 111;
    if (dirstatat_np(fd, ".", DIRSTAT_FORCE_FALLBACK, &extended.value, sizeof extended) ||
        memcmp(&extended.value, &result, sizeof result) || extended.guard != 123) return 112;
    int direct = dirstatat_np(fd, "child", 0, &sub, sizeof sub);
    int direct_errno = direct ? errno : 0;
    int alias = dirstat_np("alias", 0, &expected, sizeof expected);
    int alias_errno = alias ? errno : 0;
    if (direct || alias || sub.descendants != 2 || sub.total_size != result.total_size ||
        memcmp(&sub, &expected, sizeof sub)) {
        fprintf(stderr, "dirstat expected 2 names and %lld bytes, child rc=%d errno=%d names=%llu bytes=%lld, "
                "alias rc=%d errno=%d names=%llu bytes=%lld\n", (long long)result.total_size,
                direct, direct_errno, (unsigned long long)sub.descendants, (long long)sub.total_size,
                alias, alias_errno, (unsigned long long)expected.descendants, (long long)expected.total_size);
        return 113;
    }
    // The link is relative to child, independent of the caller's cwd. Follow
    // it as the starting path but count it only once during the walk.
    if (dirstatat_np(fd, "child/back", DIRSTAT_FORCE_FALLBACK, &sub, sizeof sub) ||
        memcmp(&sub, &result, sizeof sub)) return 127;
    // Resolve links before processing "..", both from cwd and from an open
    // directory. A missing component, file or link loop cannot be cancelled.
    if (dirstat_np("alias/../child", 0, &sub, sizeof sub) || memcmp(&sub, &expected, sizeof sub) ||
        dirstatat_np(fd, "child/back/child", DIRSTAT_FORCE_FALLBACK, &sub, sizeof sub) ||
        memcmp(&sub, &expected, sizeof sub)) return 129;
    if (dirstatat_np(fd, "child/item/..", 0, &sub, sizeof sub) != -1 || errno != ENOTDIR ||
        dirstatat_np(fd, "absent/..", 0, &sub, sizeof sub) != -1 || errno != ENOENT ||
        dirstat_np("cycle/..", 0, &sub, sizeof sub) != -1 || errno != ELOOP ||
        dirstat_np("/usr/bin/uname", 0, &sub, sizeof sub) != -1 || errno != ENOTDIR ||
        memcmp(&sub, &expected, sizeof sub)) return 130;
    file = openat(fd, "child/item", O_RDONLY);
    if (file < 0 || dirstatat_np(file, ".", 0, &sub, sizeof sub) != -1 || errno != ENOTDIR ||
        close(file)) return 131;
    memset(&sub, 0x55, sizeof sub);
    expected = sub;
    memcpy(&expected, &result, 9);
    if (dirstat_np("level", 0, &sub, 9) || memcmp(&sub, &expected, sizeof sub) ||
        dirstat_np("level", 0, &sub, 0) || memcmp(&sub, &expected, sizeof sub)) return 114;
    if (dirstat_np("level", DIRSTAT_FAST_ONLY, &sub, sizeof sub) != -1 || errno != ENOTSUP ||
        dirstat_np("level", DIRSTAT_FORCE_FALLBACK | DIRSTAT_FAST_ONLY, &sub, sizeof sub) != -1 ||
        errno != ENOTSUP) return 115;
    if (dirstatat_np(-1, "child", 0, &sub, sizeof sub) != -1 || errno != EBADF ||
        dirstatat_np(fd, "child/item", 0, &sub, sizeof sub) != -1 || errno != ENOTDIR ||
        dirstatat_np(fd, "absent", 0, &sub, sizeof sub) != -1 || errno != ENOENT) return 116;
    // Both spellings normalize to ".". PATH_MAX applies before resolution,
    // even when a directory descriptor supplies the starting point.
    char spelling[PATH_MAX + 1];
    memset(spelling, '/', PATH_MAX);
    spelling[0] = '.';
    spelling[PATH_MAX] = 0;
    if (dirstat_np(spelling, 0, &sub, sizeof sub) != -1 || errno != ENAMETOOLONG ||
        dirstatat_np(fd, spelling, DIRSTAT_FORCE_FALLBACK, &sub, sizeof sub) != -1 ||
        errno != ENAMETOOLONG) return 125;
    spelling[PATH_MAX - 1] = 0;
    if (dirstatat_np(fd, spelling, 0, &sub, sizeof sub) || memcmp(&sub, &result, sizeof sub)) return 126;
    // Absolute guest paths ignore the descriptor and work on virtual mounts.
    if (dirstatat_np(-1, "/System/Library/Frameworks", 0, &sub, sizeof sub) ||
        dirstat_np("/System/Library/Frameworks", DIRSTAT_FORCE_FALLBACK, &expected, sizeof expected) ||
        memcmp(&sub, &expected, sizeof sub)) return 117;
    // Darwin links do not fix the target type when created.
    if (symlinkat("later", fd, "deferred") || mkdirat(fd, "later", 0700) ||
        dirstatat_np(fd, "deferred", 0, &sub, sizeof sub) || sub.descendants || sub.total_size ||
        unlinkat(fd, "deferred", 0) || unlinkat(fd, "later", AT_REMOVEDIR)) return 128;
    if (unlinkat(fd, "child/back", 0) || unlinkat(fd, "second", 0) || close(fd)) return 118;
    return 0;
}

static int check_realpath_bounds(void) {
    char input[PATH_MAX], expected[PATH_MAX];
    struct { char path[PATH_MAX]; char guard; } output;
    output.guard = '!';
    if (!realpath("level/child/item", expected)) return 119;
    // The last permitted input byte holds NUL. Redundant separators
    // collapse, leaving a short physical path.
    memset(input, '/', sizeof input);
    memcpy(input, "level", 5);
    memcpy(input + sizeof input - sizeof "child/item", "child/item", sizeof "child/item");
    if (realpath(input, output.path) != output.path || strcmp(output.path, expected) || output.guard != '!') return 120;
    // The target already includes the separator after the link's name.
    memcpy(input, "short", 5);
    if (symlink("level/", "short") || !realpath(input, output.path) ||
        strcmp(output.path, expected) || output.guard != '!' || unlink("short")) return 124;
    // Expanding the short alias to "level/child" overflows the pending path.
    memset(input, '/', sizeof input);
    memcpy(input, "alias", 5);
    memcpy(input + sizeof input - sizeof "item", "item", sizeof "item");
    if (realpath(input, output.path) || errno != ENAMETOOLONG || output.guard != '!') return 121;

    // An unusually long but terminated string must still get a filesystem
    // error, even when it exceeds the general guest string reader's limit.
    const size_t size = 1024 * 1024;
    char *large = malloc(size + 1);
    if (!large) return 122;
    memset(large, 'a', size);
    large[size] = '\0';
    const int failed = realpath(large, output.path) || errno != ENAMETOOLONG || output.guard != '!';
    free(large);
    return failed ? 123 : 0;
}

static int check_walk_roots(void) {
    char *roots[] = {"level/child/item", "level/", "level/child", NULL};
    FTS *tree = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, by_name);
    FTSENT *first = tree ? fts_children(tree, 0) : NULL;
    // At initialization comparators and fts_children see the original arguments.
    if (!first || strcmp(first->fts_name, "level/") || !first->fts_link ||
        strcmp(first->fts_link->fts_name, "level/child") || !first->fts_link->fts_link ||
        strcmp(first->fts_link->fts_link->fts_name, "level/child/item")) return 79;
    if (fts_read(tree) != first || first->fts_name[0] || first->fts_namelen ||
        strcmp(first->fts_path, "level/") || first->fts_pathlen != 6) return 80;
    if (fts_set(tree, first, 0x10000 | FTS_SKIP) != 1 || errno != EINVAL ||
        first->fts_instr != FTS_NOINSTR || fts_set(tree, first, FTS_SKIP) ||
        fts_read(tree) != first || first->fts_info != FTS_DP) return 81;
    FTSENT *child = fts_read(tree);
    if (!child || strcmp(child->fts_name, "child") || child->fts_namelen != 5 ||
        strcmp(child->fts_path, "level/child") || fts_set(tree, child, FTS_SKIP) ||
        fts_read(tree) != child || child->fts_info != FTS_DP) return 82;
    FTSENT *item = fts_read(tree);
    if (!item || strcmp(item->fts_name, "item") || item->fts_info != FTS_F ||
        strcmp(item->fts_accpath, "level/child/item") || fts_read(tree) || errno || fts_close(tree)) return 83;

    // A long spelling of the same root grows the shared buffer on descent.
    char spelling[1024];
    for (size_t i = 0; i < 1018; i += 2) { spelling[i] = '.'; spelling[i + 1] = '/'; }
    memcpy(spelling + 1018, "level", 6);
    char *long_roots[] = {spelling, NULL};
    tree = fts_open(long_roots, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    first = tree ? fts_read(tree) : NULL;
    child = first ? fts_read(tree) : NULL;
    if (!child || first->fts_path != tree->fts_path || child->fts_path != first->fts_path ||
        first->fts_pathlen != 1023 || child->fts_pathlen != 1029 || strcmp(child->fts_accpath + 1018, "level/child") ||
        fts_set(tree, child, FTS_SKIP) || fts_read(tree) != child || fts_read(tree) != first ||
        strcmp(first->fts_accpath, spelling) || fts_close(tree)) return 93;
    return 0;
}

static int check_walk(const char *directory) {
    char *saved = getcwd(NULL, 0);
    if (!saved || chdir(directory) || mkdir("level", 0700) || mkdir("level/child", 0700)) return 18;
    int item = open("level/child/item", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (item < 0 || close(item)) return 19;
    char *roots[] = {"level", "", NULL};
    for (int typed = 0; typed < 2; ++typed) {
        int options = FTS_PHYSICAL | FTS_NOCHDIR | (typed ? FTS_NOSTAT_TYPE : FTS_NOSTAT);
        FTS *tree = fts_open(roots, options, by_name);
        if (!tree) return 20;
        FTSENT *e = fts_read(tree);
        if (!e || e != tree->fts_cur || e->fts_info != FTS_NS || e->fts_errno != ENOENT || e->fts_name[0]) return 21;
        e = fts_read(tree);
        if (!e || e->fts_info != FTS_D || e->fts_level || e->fts_statp || strcmp(e->fts_name, "level")) return 22;
        e = fts_read(tree);
        if (!e || e->fts_info != FTS_D || e->fts_level != 1 || strcmp(e->fts_path, "level/child")) return 23;
        // Darwin shares the current path buffer. Each ancestor retains its
        // own prefix length and its own name, including during post-order.
        if (e->fts_path != tree->fts_path || e->fts_parent->fts_path != e->fts_path ||
            e->fts_parent->fts_pathlen != 5 || strcmp(e->fts_parent->fts_name, "level")) return 91;
        e = fts_read(tree);
        if (!e || e->fts_info != (typed ? FTS_F : FTS_NSOK) || e->fts_statp || e->fts_level != 2 ||
            strcmp(e->fts_name, "item") || strcmp(e->fts_parent->fts_name, "child")) return 24;
        for (int depth = 1; depth >= 0; --depth) {
            e = fts_read(tree);
            if (!e || e->fts_info != FTS_DP || e->fts_level != depth) return 25;
            if (strcmp(e->fts_path, depth ? "level/child" : "level") ||
                (depth && e->fts_parent->fts_path != e->fts_path)) return 92;
        }
        if (fts_read(tree) || errno || fts_close(tree)) return 26;
    }
    FTS *tree = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (!tree) return 27;
    FTSENT *parent = fts_read(tree), *child = fts_children(tree, FTS_NAMEONLY);
    if (!parent || !child || child->fts_info != FTS_NSOK || strcmp(child->fts_name, "child")) return 33;
    parent->fts_number = 123;
    if (fts_set(tree, parent, FTS_AGAIN) || fts_read(tree) != parent || parent->fts_number != 123) return 34;
    child = fts_children(tree, 0);
    if (!parent || !child || child->fts_parent != parent || strcmp(child->fts_name, "child") ||
        fts_set(tree, parent, FTS_SKIP) || fts_read(tree) != parent || parent->fts_info != FTS_DP ||
        fts_close(tree)) return 28;

    char expected[PATH_MAX], actual[PATH_MAX];
    if (!realpath("level", expected) || symlink("level/child", "alias") ||
        !realpath("alias/../", actual) || strcmp(actual, expected)) return 29;
    if (realpath("level/child/item/", actual) || errno != ENOTDIR ||
        realpath("level/child/item/..", actual) || errno != ENOTDIR ||
        realpath("absent/..", actual) || errno != ENOENT) return 30;
    if (symlink("cycle", "cycle") || realpath("cycle", actual) || errno != ELOOP) return 31;
    if (!realpath("/usr//bin/uname", actual) || strcmp(actual, "/usr/bin/uname")) return 35;
    if (!realpath("/usr/sbin/sysctl", actual) || strcmp(actual, "/usr/sbin/sysctl")) return 36;
    if (realpath("/usr/bin/uname/", actual) || errno != ENOTDIR) return 37;
    if (realpath("/usr/bin/uname/..", actual) || errno != ENOTDIR) return 38;
    int bounds = check_realpath_bounds();
    if (bounds) return bounds;
    int cwd = check_walk_cwd();
    if (cwd) return cwd;
    int links = check_walk_links();
    if (links) return links;
    int root_result = check_walk_roots();
    if (root_result) return root_result;
    int at = check_links_at();
    if (at) return at;
    int stats = check_dirstat();
    if (stats) return stats;
    if (unlink("alias") || unlink("cycle") || unlink("level/child/item") ||
        rmdir("level/child") || rmdir("level") || chdir(saved)) return 32;
    free(saved);
    return 0;
}

int main(void) {
    char name[PATH_MAX];
    if (basename_r("/a//item///", name) != name || strcmp(name, "item") ||
        dirname_r("/a//item///", name) != name || strcmp(name, "/a") ||
        basename_r(NULL, name) != name || strcmp(name, ".")) return 1;
    char long_name[PATH_MAX + 1];
    memset(long_name, 'x', PATH_MAX);
    long_name[PATH_MAX] = 0;
    if (basename_r(long_name, name) || errno != ENAMETOOLONG) return 2;

    // Provider directories must be usable without an initialized disk root.
    char start[PATH_MAX];
    struct stat system_dir;
    if (!getcwd(start, sizeof start) || chdir("/System/Library/") ||
        !getcwd(name, sizeof name) || strcmp(name, "/System/Library") ||
        stat("Frameworks", &system_dir) || !S_ISDIR(system_dir.st_mode) ||
        !realpath("Frameworks/..", name) || strcmp(name, "/System/Library") ||
        chdir(start)) return 88;

    char path[] = "/tmp/alchemy-dir-XXXXXX";
    if (!mkdtemp(path)) return 3;
    struct stat directory;
    if (stat(path, &directory) || (directory.st_mode & 0777) != 0700) return 45;
    if (copyfile(path, NULL, NULL, COPYFILE_CHECK | COPYFILE_METADATA | COPYFILE_NOFOLLOW_SRC) != 0) return 17;
    int result = 3, fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
        const int immutable = check_immutable_directory(path, fd);
        if (immutable) { close(fd); rmdir(path); return immutable; }
        const struct timeval micros[2] = {{1400000000, 0}, {1400000001, 123456}};
        const struct timespec nanos[2] = {{0, UTIME_OMIT}, {1500000000, 987654300}};
        if (futimes(fd, micros) || fstat(fd, &directory) || directory.st_mtime != 1400000001 ||
            directory.st_mtimespec.tv_nsec != 123456000 || futimens(fd, nanos) ||
            stat(path, &directory) || directory.st_mtime != 1500000000 ||
            directory.st_mtimespec.tv_nsec != 987654300) {
            close(fd);
            rmdir(path);
            return 145;
        }
        int file = openat(fd, "item", O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (file >= 0 && !close(file)) {
            DIR *stream = fdopendir(fd);
            if (stream) {
                if (dirfd(stream) == fd) result = check_stream(stream);
                struct dirent **list = NULL;
                int count = scandir(path, &list, NULL, alphasort);
                if (!result && (count != 3 || strcmp(list[0]->d_name, ".") ||
                    strcmp(list[1]->d_name, "..") || strcmp(list[2]->d_name, "item"))) result = 11;
                for (int i = 0; i < count; ++i) free(list[i]);
                free(list);
            }
            if (unlinkat(fd, "item", 0)) result = 12;
            if (stream ? closedir(stream) : close(fd)) result = 13;
        } else close(fd);
    }
    if (!result) result = check_walk(path);
    if (result) return result;
    if (rmdir(path)) return 14;
    // A bad destination must terminate only the child. The parent's wait
    // status must distinguish an unmapped address from a protected page.
    pid_t child = fork();
    if (child < 0) return 15;
    if (!child) {
        basename_r("item", NULL);
        _exit(1);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV) return 16;
    if ((result = check_temporary_flags())) return result;
    if ((result = check_descriptor_times())) return result;
    if ((result = check_copy())) return result;
    puts("SDK directory passed");
    return 0;
}
