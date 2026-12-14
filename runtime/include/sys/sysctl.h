#ifndef ALCHEMY_SYS_SYSCTL_H
#define ALCHEMY_SYS_SYSCTL_H
#include "types.h"

#define CTL_MAXNAME 12
#define CTL_KERN 1
#define CTL_VM 2
#define CTL_HW 6

#define KERN_OSTYPE 1
#define KERN_OSRELEASE 2
#define KERN_OSREV 3
#define KERN_VERSION 4
#define KERN_MAXFILES 7
#define KERN_ARGMAX 8
#define KERN_HOSTNAME 10
#define KERN_MAXFILESPERPROC 29
#define KERN_OSVERSION 65

#define VM_LOADAVG 2
struct loadavg { uint32_t ldavg[3]; long fscale; };

#define HW_MACHINE 1
#define HW_MODEL 2
#define HW_NCPU 3
#define HW_BYTEORDER 4
#define HW_PAGESIZE 7
#define HW_CACHELINE 16
#define HW_L1ICACHESIZE 17
#define HW_L1DCACHESIZE 18
#define HW_L2CACHESIZE 20
#define HW_MEMSIZE 24
#define HW_AVAILCPU 25

#ifdef __cplusplus
extern "C" {
#endif
int sysctl(int *, unsigned int, void *, size_t *, void *, size_t);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
int sysctlnametomib(const char *, int *, size_t *);
#ifdef __cplusplus
}
#endif
#endif
