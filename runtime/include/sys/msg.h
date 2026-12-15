#ifndef ALCHEMY_SYS_MSG_H
#define ALCHEMY_SYS_MSG_H
#include "ipc.h"

typedef unsigned long msgqnum_t;
typedef unsigned long msglen_t;
#define MSG_NOERROR 010000

/* The Darwin LP64 control record uses four-byte field alignment. */
#pragma pack(push, 4)
struct msqid_ds {
    struct ipc_perm msg_perm;
    int msg_first, msg_last;
    msglen_t msg_cbytes;
    msgqnum_t msg_qnum;
    msglen_t msg_qbytes;
    pid_t msg_lspid, msg_lrpid;
    time_t msg_stime;
    int msg_pad1;
    time_t msg_rtime;
    int msg_pad2;
    time_t msg_ctime;
    int msg_pad3, msg_pad4[4];
};
#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif
int msgget(key_t, int);
int msgctl(int, int, struct msqid_ds*);
int msgsnd(int, const void*, size_t, int);
ssize_t msgrcv(int, void*, size_t, long, int);
#ifdef __cplusplus
}
#endif
#endif
