#ifndef ALCHEMY_SYS_SEM_H
#define ALCHEMY_SYS_SEM_H

#include "ipc.h"

/* Darwin LP64 keeps the reserved base field 32 bits wide and aligns
   the two time_t members to four bytes. */
#pragma pack(push, 4)
struct semid_ds {
    struct ipc_perm sem_perm;
    int32_t sem_base;
    unsigned short sem_nsems;
    time_t sem_otime;
    int32_t sem_pad1;
    time_t sem_ctime;
    int32_t sem_pad2, sem_pad3[4];
};
#pragma pack(pop)

struct sem {
    unsigned short semval;
    pid_t sempid;
    unsigned short semncnt, semzcnt;
};

struct sembuf {
    unsigned short sem_num;
    short sem_op, sem_flg;
};

#define GETNCNT 3
#define GETPID  4
#define GETVAL  5
#define GETALL  6
#define GETZCNT 7
#define SETVAL  8
#define SETALL  9
#define SEM_UNDO 010000

/* Strict XSI clients declare the argument union themselves. */
#if defined(_DARWIN_C_SOURCE) || (!defined(_POSIX_C_SOURCE) && !defined(_XOPEN_SOURCE))
union semun {
    int val;
    struct semid_ds *buf;
    unsigned short *array;
};
typedef union semun semun_t;
#define SEM_A 0200
#define SEM_R 0400
#endif

#ifdef __cplusplus
extern "C" {
#endif
int semget(key_t, int, int);
int semctl(int, int, int, ...);
int semop(int, struct sembuf *, size_t);
#ifdef __cplusplus
}
#endif
#endif
