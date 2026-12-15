#include <errno.h>
#include <mach/mach.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

_Static_assert(SHMLBA == 16384 && sizeof(shmatt_t) == 2, "arm64 shmat alignment and count");
_Static_assert(sizeof(struct shmid_ds) == 76 && offsetof(struct shmid_ds, shm_segsz) == 24 &&
               offsetof(struct shmid_ds, shm_nattch) == 40 && offsetof(struct shmid_ds, shm_atime) == 44 &&
               offsetof(struct shmid_ds, shm_internal) == 68, "Darwin LP64 shmid_ds");

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)
static int detached = -1, active = -1;

static int child(key_t key, int removed, unsigned char *old, unsigned char *live, pid_t parent) {
    struct shmid_ds info;
    // The parent closed its only view before this fork. Reopen by key.
    const int id = shmget(key, 0, 0);
    CHECK(id == detached);
    unsigned char *read_only = shmat(id, NULL, SHM_RDONLY);
    CHECK(read_only != MAP_FAILED && read_only[99] == 41);
    CHECK(mprotect(read_only, SHMLBA, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(shmdt(read_only) == 0 && shmctl(id, IPC_RMID, NULL) == 0);

    // A removed attachment still crosses fork, without restoring its ID.
    CHECK(shmctl(removed, IPC_STAT, &info) == -1 && errno == EINVAL);
    CHECK(old[0] == 17 && live[0] == 21 && live[2 * SHMLBA] == 42);
    old[0] = 18;
    CHECK(shmdt(old) == 0);
    CHECK(shmctl(active, IPC_STAT, &info) == 0 && info.shm_nattch == 2 && info.shm_lpid == parent);
    live[2 * SHMLBA] = 43;
    // A failed exec leaves the mapping and its attachment count intact.
    CHECK(execl("/no-such-alchemy-shm-program", "missing", (char *)NULL) == -1);
    CHECK(live[0] == 21 && shmctl(active, IPC_STAT, &info) == 0 && info.shm_nattch == 2);
    return 0; // _exit must drop the two fragments as a single attachment.
}

static int exercise(void) {
    const pid_t parent = getpid();
    const key_t key = 0x23000000 ^ parent, other = 0x24000000 ^ parent;
    const int create = IPC_CREAT | IPC_EXCL | 0600;
    struct shmid_ds info;
    const time_t before = time(NULL);
    CHECK(shmget(IPC_PRIVATE, 0, 0600) == -1 && errno == EINVAL);
    CHECK(shmget(key, 100, 0) == -1 && errno == ENOENT);
    detached = shmget(key, 100, create);
    CHECK(detached >= 0);
    CHECK(shmget(key, 100, create) == -1 && errno == EEXIST);
    CHECK(shmget(key, 101, 0) == -1 && errno == EINVAL);
    CHECK(shmctl(detached, IPC_STAT, NULL) == -1 && errno == EFAULT);
    CHECK(shmctl(detached, IPC_STAT, &info) == 0);
    CHECK(info.shm_perm.cuid == geteuid() && info.shm_perm.cgid == getegid() && info.shm_perm._key == key);
    CHECK(info.shm_cpid == parent && info.shm_segsz == 100 && !info.shm_lpid && !info.shm_nattch);
    CHECK(!info.shm_atime && !info.shm_dtime && info.shm_ctime >= before && !info.shm_internal);
    info.shm_perm.mode = 0400;
    CHECK(shmctl(detached, IPC_SET, &info) == 0);
    CHECK(shmget(key, 0, 0200) == -1 && errno == EACCES);
    if (geteuid()) CHECK(shmat(detached, NULL, 0) == MAP_FAILED && errno == EACCES);
    info.shm_perm.mode = 0600;
    CHECK(shmctl(detached, IPC_SET, &info) == 0);
    unsigned char *p = shmat(detached, NULL, 0);
    CHECK(p != MAP_FAILED && !((uintptr_t)p % SHMLBA) && !p[99]);
    CHECK(shmat(detached, p + 1, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(shmat(detached, p, 0) == MAP_FAILED && errno == ENOMEM);
    CHECK(shmdt(p + 1) == -1 && errno == EINVAL);
    *p = 6;
    unsigned char *alias = shmat(detached, NULL, SHM_RDONLY);
    CHECK(alias != MAP_FAILED && alias != p && *alias == 6);
    p[99] = 41;
    CHECK(alias[99] == 41 && shmctl(detached, IPC_STAT, &info) == 0 && info.shm_nattch == 2);
    CHECK(shmdt(alias) == 0 && shmdt(p) == 0);
    CHECK(shmdt(p) == -1 && errno == EINVAL);
    CHECK(shmat(detached, (void *)((uintptr_t)p + 3), SHM_RND) == p && shmdt(p) == 0);
    CHECK(shmctl(detached, IPC_STAT, &info) == 0 && !info.shm_nattch && info.shm_lpid == parent);
    CHECK(info.shm_atime >= before && info.shm_dtime >= before);

    active = shmget(other, SHMLBA, create);
    CHECK(active >= 0);
    unsigned char *old = shmat(active, NULL, 0);
    CHECK(old != MAP_FAILED);
    old[0] = 17;
    const int removed = active;
    CHECK(shmctl(removed, IPC_RMID, NULL) == 0);
    CHECK(shmat(removed, NULL, 0) == MAP_FAILED && errno == EINVAL);
    active = shmget(other, 3 * SHMLBA, create);
    CHECK(active >= 0 && active != removed);
    unsigned char *live = shmat(active, NULL, 0);
    CHECK(live != MAP_FAILED && !live[0] && old[0] == 17);
    alias = shmat(active, NULL, SHM_RDONLY);
    CHECK(alias != MAP_FAILED);
    CHECK(mprotect(alias + SHMLBA, SHMLBA, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(shmdt(alias) == 0);
    live[0] = 21;
    live[2 * SHMLBA] = 42;
    CHECK(munmap(live + SHMLBA, SHMLBA) == 0);
    CHECK(shmctl(active, IPC_STAT, &info) == 0 && info.shm_nattch == 1);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(child(key, removed, old, live, parent));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    CHECK(shmget(key, 0, 0) == -1 && errno == ENOENT);
    detached = -1;
    CHECK(old[0] == 18 && live[2 * SHMLBA] == 43 && live[0] == 21);
    CHECK(shmctl(active, IPC_STAT, &info) == 0 && info.shm_nattch == 1 && info.shm_dtime >= before);
    // A Mach alias cannot outlive this attachment's backing. An independent
    // copy is safe and must keep the original bytes after the last detach.
    vm_address_t target = 0;
    vm_prot_t current = 0, maximum = 0;
    CHECK(vm_remap(mach_task_self(), &target, SHMLBA, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                   (vm_address_t)old, 0, &current, &maximum, VM_INHERIT_NONE) == KERN_NOT_SUPPORTED);
    CHECK(!target);
    CHECK(vm_remap(mach_task_self(), &target, SHMLBA, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                   (vm_address_t)old, 1, &current, &maximum, VM_INHERIT_NONE) == KERN_SUCCESS);
    old[0] = 19;
    CHECK(shmdt(old) == 0 && shmdt(live) == 0);
    CHECK(*(unsigned char *)target == 18 && vm_deallocate(mach_task_self(), target, SHMLBA) == KERN_SUCCESS);
    CHECK(shmctl(active, IPC_STAT, &info) == 0 && !info.shm_nattch);
    CHECK(shmctl(active, IPC_RMID, NULL) == 0);
    active = -1;
    return 0;
}

int main(void) {
    const int line = exercise();
    if (detached >= 0) shmctl(detached, IPC_RMID, NULL);
    if (active >= 0) shmctl(active, IPC_RMID, NULL);
    if (line) {
        printf("System V shared memory check failed on line %d\n", line);
        return line;
    }
    puts("SDK System V shared memory passed");
    return 0;
}
