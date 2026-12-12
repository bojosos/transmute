#ifndef ALCHEMY_SYS_WAIT_H
#define ALCHEMY_SYS_WAIT_H
#include "../signal.h"
#include "resource.h"

typedef enum { P_ALL = 0, P_PID = 1, P_PGID = 2 } idtype_t;
#define WNOHANG 0x01
#define WUNTRACED 0x02
#define WEXITED 0x04
#define WSTOPPED 0x08
#define WCONTINUED 0x10
#define WNOWAIT 0x20

/* Darwin encodes a continued child as a stop record carrying SIGCONT. */
#define WEXITSTATUS(status) (((status) >> 8) & 255)
#define WTERMSIG(status) ((status) & 127)
#define WCOREDUMP(status) ((status) & 128)
#define WSTOPSIG(status) ((status) >> 8)
#define WIFEXITED(status) (WTERMSIG(status) == 0)
#define WIFSIGNALED(status) (WTERMSIG(status) != 0 && WTERMSIG(status) != 127)
#define WIFSTOPPED(status) (WTERMSIG(status) == 127 && WSTOPSIG(status) != SIGCONT)
#define WIFCONTINUED(status) (WTERMSIG(status) == 127 && WSTOPSIG(status) == SIGCONT)

#ifdef __cplusplus
extern "C" {
#endif
pid_t wait(int *);
pid_t waitpid(pid_t, int *, int);
pid_t wait3(int *, int, struct rusage *);
pid_t wait4(pid_t, int *, int, struct rusage *);
int waitid(idtype_t, id_t, siginfo_t *, int);
#ifdef __cplusplus
}
#endif
#endif
