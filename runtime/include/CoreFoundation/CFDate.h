#ifndef ALCHEMY_CFDATE_H
#define ALCHEMY_CFDATE_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef const struct __CFDate *CFDateRef;
CFTypeID CFDateGetTypeID(void);
CFDateRef CFDateCreate(CFAllocatorRef, CFAbsoluteTime);
CFAbsoluteTime CFDateGetAbsoluteTime(CFDateRef);
CFTimeInterval CFDateGetTimeIntervalSinceDate(CFDateRef, CFDateRef);
CFComparisonResult CFDateCompare(CFDateRef, CFDateRef, void *);
#ifdef __cplusplus
}
#endif
#endif
