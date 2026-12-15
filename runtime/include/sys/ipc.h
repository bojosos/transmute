#ifndef ALCHEMY_SYS_IPC_H
#define ALCHEMY_SYS_IPC_H
#include "../alchemy_c.h"

struct ipc_perm {
    uid_t uid;
    gid_t gid;
    uid_t cuid;
    gid_t cgid;
    mode_t mode;
    unsigned short _seq;
    key_t _key;
};

#define IPC_PRIVATE ((key_t)0)
#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define IPC_NOWAIT 04000
#define IPC_RMID 0
#define IPC_SET  1
#define IPC_STAT 2
#define IPC_R 0400
#define IPC_W 0200
#define IPC_M 010000

#ifdef __cplusplus
extern "C" {
#endif
key_t ftok(const char*, int);
#ifdef __cplusplus
}
#endif
#endif
