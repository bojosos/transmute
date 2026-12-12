#include <dirent.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(offsetof(struct dirent, d_name) == 21 && sizeof(struct dirent) == 1048, "Darwin dirent ABI");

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

int main(void) {
    char name[PATH_MAX];
    if (basename_r("/a//item///", name) != name || strcmp(name, "item") ||
        dirname_r("/a//item///", name) != name || strcmp(name, "/a") ||
        basename_r(NULL, name) != name || strcmp(name, ".")) return 1;
    char long_name[PATH_MAX + 1];
    memset(long_name, 'x', PATH_MAX);
    long_name[PATH_MAX] = 0;
    if (basename_r(long_name, name) || errno != ENAMETOOLONG) return 2;

    char path[] = "/tmp/alchemy-dir-XXXXXX";
    if (!mkdtemp(path)) return 3;
    if (copyfile(path, NULL, NULL, COPYFILE_CHECK | COPYFILE_METADATA | COPYFILE_NOFOLLOW_SRC) != 0) return 17;
    int result = 3, fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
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
    if (rmdir(path)) return 14;
    if (result) return result;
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
    puts("SDK directory passed");
    return 0;
}
