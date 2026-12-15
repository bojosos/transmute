#ifndef ALCHEMY_UNISTD_H
#define ALCHEMY_UNISTD_H
#include "alchemy_c.h"

#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#ifndef _POSIX_VDISABLE
#define _POSIX_VDISABLE ((unsigned char)0xff)
#endif
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

#define _SC_ARG_MAX 1
#define _SC_CHILD_MAX 2
#define _SC_CLK_TCK 3
#define _SC_NGROUPS_MAX 4
#define _SC_OPEN_MAX 5
#define _SC_JOB_CONTROL 6
#define _SC_SAVED_IDS 7
#define _SC_VERSION 8
#define _SC_LINE_MAX 15
#define _SC_STREAM_MAX 26
#define _POSIX_ASYNCHRONOUS_IO (-1)
#define _SC_ASYNCHRONOUS_IO 28
#define _SC_PAGESIZE 29
#define _SC_PAGE_SIZE _SC_PAGESIZE
#define _SC_MEMORY_PROTECTION 32
#define _POSIX_SEMAPHORES (-1)
#define _POSIX_SHARED_MEMORY_OBJECTS (-1)
#define _SC_SEMAPHORES 37
#define _SC_FSYNC 38
#define _SC_SHARED_MEMORY_OBJECTS 39
#define _SC_AIO_LISTIO_MAX 42
#define _SC_AIO_MAX 43
#define _SC_AIO_PRIO_DELTA_MAX 44
#define _SC_MAPPED_FILES 47
#define _SC_SEM_NSEMS_MAX 49
#define _SC_SEM_VALUE_MAX 50
#define _SC_IOV_MAX 56
#define _SC_NPROCESSORS_CONF 57
#define _SC_GETGR_R_SIZE_MAX 70
#define _SC_GETPW_R_SIZE_MAX 71
#define _SC_HOST_NAME_MAX 72
#define _SC_LOGIN_NAME_MAX 73
#define _SC_MONOTONIC_CLOCK 74
#define _SC_SHELL 78
#define _SC_SPAWN 79
#define _SC_THREAD_DESTRUCTOR_ITERATIONS 85
#define _SC_THREAD_KEYS_MAX 86
#define _SC_THREAD_SAFE_FUNCTIONS 91
#define _SC_THREAD_STACK_MIN 93
#define _SC_THREADS 96
#define _SC_PHYS_PAGES 200
#define _PC_LINK_MAX 1
#define _PC_NAME_MAX 4
#define _PC_PATH_MAX 5
#define _PC_PIPE_BUF 6
#define _CS_PATH 1
#define _CS_DARWIN_USER_DIR 65536
#define _CS_DARWIN_USER_TEMP_DIR 65537
#define _CS_DARWIN_USER_CACHE_DIR 65538

#ifdef __cplusplus
extern "C" {
#endif
extern char **environ;
pid_t fork(void);
pid_t vfork(void);
void _exit(int) __attribute__((noreturn));
int execl(const char *, const char *, ...);
int execle(const char *, const char *, ...);
int execlp(const char *, const char *, ...);
int execv(const char *, char *const []);
int execve(const char *, char *const [], char *const []);
int execvp(const char *, char *const []);
int execvP(const char *, const char *, char *const []);
pid_t getpgid(pid_t);
pid_t getpgrp(void);
int setpgid(pid_t, pid_t);
pid_t setpgrp(void);
pid_t getsid(pid_t);
pid_t setsid(void);
int nice(int);
int pause(void);
unsigned alarm(unsigned);
typedef unsigned int useconds_t;
useconds_t ualarm(useconds_t, useconds_t);

int getgroups(int, gid_t []);
int setgroups(int, const gid_t *);
int setuid(uid_t);
int seteuid(uid_t);
int setreuid(uid_t, uid_t);
int setgid(gid_t);
int setegid(gid_t);
int setregid(gid_t, gid_t);
char *getlogin(void);
int getlogin_r(char *, size_t);
int getpagesize(void);
int getdtablesize(void);
size_t confstr(int, char *, size_t);
long pathconf(const char *, int);
long fpathconf(int, int);
int access(const char *, int);
int issetugid(void);
int faccessat(int, const char *, int, int);
int fchdir(int);
int chown(const char *, uid_t, gid_t);
int fchown(int, uid_t, gid_t);
int lchown(const char *, uid_t, gid_t);
int fchownat(int, const char *, uid_t, gid_t, int);
int linkat(int, const char *, int, const char *, int);
int symlinkat(const char *, int, const char *);
ssize_t readlinkat(int, const char *, char *, size_t);
ssize_t pread(int, void *, size_t, off_t);
ssize_t pwrite(int, const void *, size_t, off_t);
int fsync(int);
void sync(void);
char *ttyname(int);
int ttyname_r(int, char *, size_t);
pid_t tcgetpgrp(int);
int tcsetpgrp(int, pid_t);
#ifdef __cplusplus
}
#endif
#endif
