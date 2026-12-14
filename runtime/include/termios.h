/* Darwin LP64 terminal attributes supported by Alchemy. */
#ifndef ALCHEMY_TERMIOS_H
#define ALCHEMY_TERMIOS_H
#include "alchemy_c.h"
typedef unsigned long tcflag_t;
typedef unsigned long speed_t;
typedef unsigned char cc_t;
#define NCCS 20
struct termios {
    tcflag_t c_iflag, c_oflag, c_cflag, c_lflag;
    cc_t c_cc[NCCS];
    speed_t c_ispeed, c_ospeed;
};
#define VEOF 0
#define VEOL 1
#define VEOL2 2
#define VERASE 3
#define VWERASE 4
#define VKILL 5
#define VREPRINT 6
#define VINTR 8
#define VQUIT 9
#define VSUSP 10
#define VDSUSP 11
#define VSTART 12
#define VSTOP 13
#define VLNEXT 14
#define VDISCARD 15
#define VMIN 16
#define VTIME 17
#define VSTATUS 18
#define ICRNL 0x100
#define OPOST 1
#define ONLCR 2
#define CSIZE 0x300
#define CS8 0x300
#define CREAD 0x800
#define PARENB 0x1000
#define HUPCL 0x4000
#define ECHOE 2
#define ECHOK 4
#define ECHO 8
#define ECHONL 0x10
#define ECHOCTL 0x40
#define ISIG 0x80
#define ICANON 0x100
#define IEXTEN 0x400
#define TCSANOW 0
#define TCSADRAIN 1
#define TCSAFLUSH 2
#define TCSASOFT 0x10
#ifdef __cplusplus
extern "C" {
#endif
void cfmakeraw(struct termios *);
int cfsetspeed(struct termios *, speed_t);
int tcgetattr(int, struct termios *);
int tcsetattr(int, int, const struct termios *);
#ifdef __cplusplus
}
#endif
#endif
