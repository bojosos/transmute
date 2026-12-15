#ifndef ALCHEMY_SYS_SHM_H
#define ALCHEMY_SYS_SHM_H
#include "ipc.h"

typedef unsigned short shmatt_t;

#define SHM_RDONLY 010000
#define SHM_RND    020000
#define SHM_R IPC_R
#define SHM_W IPC_W
#if defined(__arm64__) || defined(__aarch64__)
#define SHMLBA 16384
#else
#define SHMLBA 4096
#endif

/* Darwin's LP64 IPC records use four-byte alignment even for time_t. */
#pragma pack(push, 4)
struct shmid_ds {
    struct ipc_perm shm_perm;
    size_t shm_segsz;
    pid_t shm_lpid, shm_cpid;
    shmatt_t shm_nattch;
    time_t shm_atime, shm_dtime, shm_ctime;
    void *shm_internal;
};
#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif
int shmget(key_t, size_t, int);
void *shmat(int, const void *, int);
int shmdt(const void *);
int shmctl(int, int, struct shmid_ds *);
#ifdef __cplusplus
}
#endif
#endif
