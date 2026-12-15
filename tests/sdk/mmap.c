#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int file_access(size_t page, int write_only, int read_only) {
    const int rw = PROT_READ | PROT_WRITE;
    if (mmap(NULL, page, PROT_READ, MAP_PRIVATE, write_only, 0) != MAP_FAILED || errno != EACCES ||
        mmap(NULL, page, PROT_NONE, MAP_PRIVATE, write_only, 0) != MAP_FAILED || errno != EACCES ||
        mmap(NULL, page, PROT_READ, MAP_PRIVATE, -1, 0) != MAP_FAILED || errno != EBADF) return 1;
    unsigned char *slot = mmap(NULL, page, rw, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (slot == MAP_FAILED) return 2;
    slot[0] = 77;
    if (mmap(slot, page, PROT_READ, MAP_PRIVATE | MAP_FIXED, write_only, 0) != MAP_FAILED ||
        errno != EACCES || slot[0] != 77) return 3;
    if (mmap(slot, page, PROT_READ, MAP_SHARED | MAP_FIXED, read_only, 0) != MAP_FAILED ||
        errno != EINVAL || slot[0] != 77 || munmap(slot, page)) return 4;

    // A readable descriptor permits private writes. Its offset and backing
    // file remain unchanged by the mapping and its private stores.
    if (lseek(read_only, 17, SEEK_SET) != 17) return 5;
    unsigned char *copy = mmap(NULL, page, rw, MAP_PRIVATE, read_only, page);
    if (copy == MAP_FAILED || copy[2] != 'B' || lseek(read_only, 0, SEEK_CUR) != 17) return 6;
    copy[2] = 'Z';
    unsigned char byte;
    if (munmap(copy, page) || pread(read_only, &byte, 1, page + 2) != 1 || byte != 'B') return 7;
    return 0;
}

static int fixed_view(size_t page, int first, int second, int read_only) {
    const int rw = PROT_READ | PROT_WRITE, fixed = MAP_SHARED | MAP_FIXED;
    unsigned char *original = mmap(NULL, page + 2, rw, MAP_SHARED, first, 0);
    unsigned char *alias = mmap(NULL, 2 * page, rw, MAP_SHARED, first, 0);
    if (original == MAP_FAILED || alias == MAP_FAILED || original == alias) return 8;
    original[page + 2] = 'A';
    if (alias[page + 2] != 'A') return 9;
    if (mmap(original, page, rw, fixed, second, 0) != MAP_FAILED || errno != EINVAL ||
        mmap(original + 1, page + 1, rw, fixed, second, 0) != MAP_FAILED || errno != EINVAL ||
        mmap(original, page + 1, rw, fixed, read_only, 0) != MAP_FAILED || errno != EACCES ||
        original[page + 2] != 'A') return 10;

    // Different lengths with the same page extent replace both pages. The
    // old alias stays on the first file. The new view writes to the second.
    if (mmap(original, page + 1, rw, fixed, second, 0) != original ||
        original[page + 2] != 'B' || alias[page + 2] != 'A') return 11;
    original[page + 2] = 'C';
    unsigned char byte;
    if (msync(original, 2 * page, MS_SYNC) || pread(second, &byte, 1, page + 2) != 1 ||
        byte != 'C' || alias[page + 2] != 'A') return 12;
    if (mmap(original, 2 * page, PROT_READ, fixed, read_only, 0) != original ||
        original[page + 2] != 'C' || mprotect(original, 2 * page, rw) != -1 || errno != EACCES) return 13;
    if (munmap(original, page + 1) || munmap(alias, 2 * page)) return 14;
    return 0;
}

static int partial_page(size_t page, int fd) {
    const size_t end = page / 2;
    if (ftruncate(fd, end)) return 15;
    unsigned char *view = mmap(NULL, end, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) return 16;
    for (size_t i = end; i < page; ++i) if (view[i]) return 17;
    view[end - 1] = 'D';
    view[end + 1] = 'E';
    view[page - 1] = 'F';
    unsigned char byte;
    if (msync(view, page, MS_SYNC) || munmap(view, end) || lseek(fd, 0, SEEK_END) != (off_t)end ||
        pread(fd, &byte, 1, end - 1) != 1 || byte != 'D' || pread(fd, &byte, 1, end)) return 18;
    return 0;
}

static int same_time(struct timespec a, struct timespec b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

static int mapped_times(size_t page) {
    const struct timespec old[2] = {{0, UTIME_OMIT}, {1500000000, 123456700}};
    const int rw = PROT_READ | PROT_WRITE;
    char name[] = "/tmp/alchemy-map-time-XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || ftruncate(fd, 5 * page) || lseek(fd, 17, SEEK_SET) != 17) return 22;
    int reader = open(name, O_RDONLY);
    unsigned char *view = mmap(NULL, 5 * page, PROT_READ, MAP_SHARED, fd, 0);
    unsigned char *alias = mmap(NULL, 5 * page, PROT_READ, MAP_SHARED, reader, 0);
    struct stat before, after;
    if (reader < 0 || view == MAP_FAILED || alias == MAP_FAILED || futimens(fd, old) || stat(name, &before))
        return 23;
    // Neither merely making a view writable nor syncing a clean range is a store.
    if (msync(alias, page, MS_SYNC) || mprotect(view, 5 * page, rw) || msync(view, page, MS_ASYNC) ||
        fstat(fd, &after) || !same_time(before.st_mtimespec, after.st_mtimespec) ||
        !same_time(before.st_ctimespec, after.st_ctimespec)) return 24;
    usleep(30000);
    view[7] = 45;
    if (alias[7] != 45 || msync(alias, 1024, MS_SYNC) || fsync(fd) || stat(name, &after) ||
        same_time(before.st_mtimespec, after.st_mtimespec) || same_time(before.st_ctimespec, after.st_ctimespec) ||
        lseek(fd, 0, SEEK_CUR) != 17) return 25;

    // The dirty indication is consumed once across aliases. A new store
    // survives a protection downgrade until MS_ASYNC.
    if (futimens(fd, old) || msync(view, page, MS_SYNC) || fstat(fd, &before) ||
        !same_time(old[1], before.st_mtimespec)) return 26;
    view[7] = 46;
    if (mprotect(view, page, PROT_READ) || msync(view, page, MS_ASYNC) ||
        fstat(fd, &after) || same_time(before.st_mtimespec, after.st_mtimespec)) return 27;

    // Leave the last page mapped while reusing the original descriptor
    // for a different file. No explicit sync before munmap.
    if (munmap(view + page, 3 * page) || munmap(view, page) || futimens(fd, old) || close(fd))
        return 28;
    char other[] = "/tmp/alchemy-map-other-XXXXXX";
    int replacement = mkstemp(other);
    if (replacement < 0 || futimens(replacement, old) || fstat(reader, &before) ||
        !same_time(old[1], before.st_mtimespec)) return 29;
    view[4 * page + 1] = 47;
    if (munmap(view + 4 * page, page) || fstat(reader, &after) || same_time(old[1], after.st_mtimespec) ||
        fstat(replacement, &after) || !same_time(old[1], after.st_mtimespec) || after.st_size ||
        munmap(alias, 5 * page) || close(reader) || close(replacement) || unlink(name) || unlink(other)) return 30;
    return 0;
}

int main(void) {
    const size_t page = (size_t)getpagesize();
    char first_name[] = "/tmp/alchemy-map-a-XXXXXX", second_name[] = "/tmp/alchemy-map-b-XXXXXX";
    int first = mkstemp(first_name), second = mkstemp(second_name);
    if (page != 16384 || first < 0 || second < 0 || ftruncate(first, 2 * page) ||
        ftruncate(second, 2 * page) || pwrite(second, "B", 1, page + 2) != 1) return 19;
    int write_only = open(first_name, O_WRONLY), read_only = open(second_name, O_RDONLY);
    if (write_only < 0 || read_only < 0 || unlink(first_name) || unlink(second_name)) return 20;
    int rc = file_access(page, write_only, read_only);
    if (!rc) rc = fixed_view(page, first, second, read_only);
    if (!rc) rc = partial_page(page, first);
    if (!rc) rc = mapped_times(page);
    if (rc) return rc;
    if (close(write_only) || close(read_only) || close(first) || close(second)) return 21;
    puts("SDK mmap passed");
    return 0;
}
