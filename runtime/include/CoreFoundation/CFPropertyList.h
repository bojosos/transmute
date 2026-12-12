#ifndef ALCHEMY_CFPROPERTYLIST_H
#define ALCHEMY_CFPROPERTYLIST_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct __CFReadStream *CFReadStreamRef;
typedef CFIndex CFPropertyListFormat;
typedef CFOptionFlags CFPropertyListMutabilityOptions;
enum {
    kCFPropertyListOpenStepFormat = 1,
    kCFPropertyListXMLFormat_v1_0 = 100,
    kCFPropertyListBinaryFormat_v1_0 = 200
};
enum { kCFPropertyListImmutable = 0, kCFPropertyListMutableContainers = 1,
       kCFPropertyListMutableContainersAndLeaves = 2 };
enum { kCFPropertyListReadCorruptError = 3840, kCFPropertyListReadUnknownVersionError = 3841,
       kCFPropertyListReadStreamError = 3842, kCFPropertyListWriteStreamError = 3851 };
Boolean CFPropertyListIsValid(CFPropertyListRef, CFPropertyListFormat);
CFPropertyListRef CFPropertyListCreateDeepCopy(CFAllocatorRef, CFPropertyListRef, CFOptionFlags);
CFDataRef CFPropertyListCreateData(CFAllocatorRef, CFPropertyListRef, CFPropertyListFormat, CFOptionFlags, CFErrorRef *);
CFPropertyListRef CFPropertyListCreateWithData(CFAllocatorRef, CFDataRef, CFOptionFlags, CFPropertyListFormat *, CFErrorRef *);
CFPropertyListRef CFPropertyListCreateWithStream(CFAllocatorRef, CFReadStreamRef, CFIndex, CFOptionFlags,
                                                 CFPropertyListFormat *, CFErrorRef *);
CFDataRef CFPropertyListCreateXMLData(CFAllocatorRef, CFPropertyListRef);
CFPropertyListRef CFPropertyListCreateFromXMLData(CFAllocatorRef, CFDataRef, CFOptionFlags, CFStringRef *);
#ifdef __cplusplus
}
#endif
#endif
