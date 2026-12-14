#ifndef ALCHEMY_SYS_UTSNAME_H
#define ALCHEMY_SYS_UTSNAME_H

#define _SYS_NAMELEN 256
struct utsname {
    char sysname[_SYS_NAMELEN], nodename[_SYS_NAMELEN], release[_SYS_NAMELEN];
    char version[_SYS_NAMELEN], machine[_SYS_NAMELEN];
};

#ifdef __cplusplus
extern "C" {
#endif
int uname(struct utsname *);
#ifdef __cplusplus
}
#endif
#endif
