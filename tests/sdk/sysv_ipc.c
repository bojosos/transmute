#include <errno.h>
#include <limits.h>
#include <semaphore.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(struct ipc_perm) == 24 && offsetof(struct ipc_perm, _key) == 20, "ipc_perm ABI");
_Static_assert(sizeof(struct msqid_ds) == 116 && offsetof(struct msqid_ds, msg_rtime) == 76, "msqid_ds ABI");
_Static_assert(sizeof(struct semid_ds) == 72 && offsetof(struct semid_ds, sem_ctime) == 44, "semid_ds ABI");
_Static_assert(sizeof(struct sembuf) == 6, "sembuf ABI");

struct packet { long type; char body[12]; };

static int ipc_limits(void) {
    int sets, per_set, total, mib[CTL_MAXNAME];
    size_t size = sizeof sets, count = CTL_MAXNAME;
    if (sysctlbyname("kern.sysv.semmni", &sets, &size, NULL, 0) || size != sizeof sets || sets < 1 ||
        sysctlbyname("kern.sysv.semmsl", &per_set, &size, NULL, 0) || per_set < 2 ||
        sysctlnametomib("kern.sysv.semmns", mib, &count) || count > CTL_MAXNAME ||
        sysctl(mib, (unsigned)count, &total, &size, NULL, 0) || size != sizeof total ||
        total != sets * per_set || sysconf(_SC_SEM_NSEMS_MAX) != total ||
        sysconf(_SC_SEM_VALUE_MAX) != SEM_VALUE_MAX) return 40;
    long long pages, maximum;
    size = sizeof pages;
    if (sysctlbyname("kern.sysv.shmall", &pages, &size, NULL, 0) || size != sizeof pages ||
        sysctlbyname("kern.sysv.shmmax", &maximum, &size, NULL, 0) || size != sizeof maximum ||
        maximum <= 0 || maximum > pages * sysconf(_SC_PAGESIZE)) return 41;
    errno = 0;
    if (sysconf(_SC_SEMAPHORES) != -1 || sysconf(_SC_SHARED_MEMORY_OBJECTS) != -1 || errno) return 42;
    return 0;
}

static int semaphores(int id, time_t start) {
    struct semid_ds info;
    union semun arg = {.buf = &info};
    if (semctl(id, 0, IPC_STAT, arg) || info.sem_perm.uid != geteuid() || info.sem_perm.cuid != geteuid() ||
        info.sem_perm.gid != getegid() || info.sem_perm.cgid != getegid() || (info.sem_perm.mode & 0777) != 0600 ||
        info.sem_nsems != 2 || info.sem_otime || info.sem_ctime < start) return 10;
    unsigned short values[2] = {1, 2};
    arg.array = values;
    if (semctl(id, 0, SETALL, arg) || semctl(id, 1, GETPID) != getpid()) return 11;
    // Both operations target one cell. The first would succeed in isolation.
    struct sembuf ops[] = {{0, -1, IPC_NOWAIT}, {0, -1, IPC_NOWAIT}};
    if (semop(id, ops, 2) != -1 || errno != EAGAIN || semctl(id, 0, GETVAL) != 1) return 12;
    ops[1].sem_op = 0;
    if (semop(id, ops, 2) || semctl(id, 0, GETVAL) || semctl(id, 0, GETPID) != getpid()) return 13;
    info.sem_perm.mode = 0400;
    info.sem_perm.uid = 123;
    arg.buf = &info;
    if (semctl(id, 0, IPC_SET, arg) || semctl(id, 0, IPC_STAT, arg) ||
        info.sem_perm.uid != 123 || info.sem_perm.cuid != geteuid()) return 14;
    arg.val = 1;
    if (geteuid() && (semctl(id, 0, SETVAL, arg) != -1 || errno != EACCES)) return 15;
    info.sem_perm.mode = 0600;
    info.sem_perm.uid = geteuid();
    arg.buf = &info;
    if (semctl(id, 0, IPC_SET, arg)) return 16;
    arg.val = 1;
    return semctl(id, 0, SETVAL, arg) ? 17 : 0;
}

static int messages(int id, time_t start) {
    struct msqid_ds info;
    if (msgctl(id, IPC_STAT, &info) || info.msg_perm.uid != geteuid() || info.msg_perm.cgid != getegid() ||
        (info.msg_perm.mode & 0777) != 0600 || info.msg_qnum || info.msg_cbytes || info.msg_lspid ||
        info.msg_lrpid || info.msg_stime || info.msg_rtime || info.msg_ctime < start || !info.msg_qbytes) return 20;
    info.msg_qbytes = 9;
    if (msgctl(id, IPC_SET, &info)) return 21;
    struct packet packet = {0, "abcd"};
    if (msgsnd(id, &packet, 4, IPC_NOWAIT) != -1 || errno != EINVAL) return 22;
    packet.type = 7;
    if (msgsnd(id, &packet, 4, IPC_NOWAIT)) return 23;
    packet.type = 2;
    if (msgsnd(id, &packet, 5, IPC_NOWAIT) || msgsnd(id, &packet, 1, IPC_NOWAIT) != -1 || errno != EAGAIN ||
        msgctl(id, IPC_STAT, &info) || info.msg_qnum != 2 || info.msg_cbytes != 9 ||
        info.msg_lspid != getpid() || info.msg_stime < start) return 24;
    if (msgrcv(id, &packet, 2, 2, IPC_NOWAIT) != -1 || errno != E2BIG ||
        msgrcv(id, &packet, 2, 2, MSG_NOERROR | IPC_NOWAIT) != 2 || packet.type != 2 ||
        memcmp(packet.body, "ab", 2)) return 25;
    if (msgrcv(id, &packet, 4, -6, IPC_NOWAIT) != -1 || errno != ENOMSG ||
        msgrcv(id, &packet, 4, -7, IPC_NOWAIT) != 4 || packet.type != 7) return 26;
    packet.type = 42;
    return msgsnd(id, &packet, 0, IPC_NOWAIT) ? 27 : 0;
}

static int child(key_t key, int queue, int set) {
    if (msgget(key, 0) != queue || semget(key, 0, 0) != set) return 30;
    struct packet packet;
    if (msgrcv(queue, &packet, 0, 0, IPC_NOWAIT) || packet.type != 42) return 31;
    struct sembuf op = {0, -1, IPC_NOWAIT};
    if (semop(set, &op, 1) || semctl(set, 0, GETPID) != getpid()) return 32;
    packet.type = 81;
    memcpy(packet.body, "guest", 6);
    return msgsnd(queue, &packet, 6, IPC_NOWAIT) ? 33 : 0;
}

static int exchange(key_t key, int queue, int set) {
    pid_t pid = fork();
    if (!pid) _exit(child(key, queue, set));
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 34;
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    struct msqid_ds info;
    struct packet reply;
    if (msgctl(queue, IPC_STAT, &info) || info.msg_lspid != pid || info.msg_lrpid != pid || !info.msg_rtime ||
        semctl(set, 0, GETVAL) || semctl(set, 0, GETPID) != pid ||
        msgrcv(queue, &reply, sizeof reply.body, 81, IPC_NOWAIT) != 6 || memcmp(reply.body, "guest", 6)) return 35;
    return 0;
}

int main(void) {
    int limits = ipc_limits();
    if (limits) return limits;
    if (ftok(".", 'm') == (key_t)-1) return 1;
    const key_t key = 0x21000000 | (getpid() & 0x00ffffff);
    const time_t start = time(NULL);
    int flags = IPC_CREAT | IPC_EXCL | 0600;
    int queue = msgget(key, flags);
    if (queue < 0) return 2;
    int set = semget(key, 2, flags);
    int error = set < 0 ? 3 : 0;
    if (!error && (msgget(key, flags) != -1 || errno != EEXIST ||
                   semget(key, 2, flags) != -1 || errno != EEXIST)) error = 4;
    if (!error) error = semaphores(set, start);
    if (!error) error = messages(queue, start);
    if (!error) error = exchange(key, queue, set);
    if (set >= 0 && semctl(set, 0, IPC_RMID) && !error) error = 5;
    if (msgctl(queue, IPC_RMID, NULL) && !error) error = 6;
    if (error) return error;
    int replacement = msgget(key, flags);
    if (replacement < 0) return 7;
    struct msqid_ds info;
    int stale = msgctl(queue, IPC_STAT, &info) == -1 && errno == EINVAL;
    if (msgctl(replacement, IPC_RMID, NULL) || !stale) return 8;
    puts("SDK System V IPC passed");
    return 0;
}
