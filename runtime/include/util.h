/* Alchemy's Darwin pseudo-terminal interfaces. */
#ifndef ALCHEMY_UTIL_H
#define ALCHEMY_UTIL_H
#include <sys/ioctl.h>
#include <termios.h>
#ifdef __cplusplus
extern "C" {
#endif
int openpty(int *, int *, char *, struct termios *, struct winsize *);
pid_t forkpty(int *, char *, struct termios *, struct winsize *);
int login_tty(int);
#ifdef __cplusplus
}
#endif
#endif
