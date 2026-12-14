/* Independently authored Darwin <sys/ioctl.h> declarations. */
#ifndef ALCHEMY_SYS_IOCTL_H
#define ALCHEMY_SYS_IOCTL_H
#include "alchemy_c.h"
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
#define TIOCGETA 0x40487413UL
#define TIOCSETA 0x80487414UL
#define TIOCSETAW 0x80487415UL
#define TIOCSETAF 0x80487416UL
#define TIOCSCTTY 0x20007461UL
#define TIOCSWINSZ 0x80087467UL
#define TIOCGWINSZ 0x40087468UL
#define TIOCSPGRP 0x80047476UL
#define TIOCGPGRP 0x40047477UL
#ifdef __cplusplus
extern "C" {
#endif
int ioctl(int, unsigned long, ...);
#ifdef __cplusplus
}
#endif
#endif
