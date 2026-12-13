#ifndef ALCHEMY_FSEVENTS_H
#define ALCHEMY_FSEVENTS_H

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct __FSEventStream *FSEventStreamRef;
typedef const struct __FSEventStream *ConstFSEventStreamRef;
typedef uint64_t FSEventStreamEventId;
typedef uint32_t FSEventStreamCreateFlags;
typedef uint32_t FSEventStreamEventFlags;
#define kFSEventStreamEventIdSinceNow ((FSEventStreamEventId)-1)

enum {
    kFSEventStreamCreateFlagNone = 0,
    kFSEventStreamCreateFlagUseCFTypes = 1,
    kFSEventStreamCreateFlagNoDefer = 2,
    kFSEventStreamCreateFlagWatchRoot = 4,
    kFSEventStreamCreateFlagIgnoreSelf = 8,
    kFSEventStreamCreateFlagFileEvents = 0x10,
    kFSEventStreamCreateFlagMarkSelf = 0x20,
    kFSEventStreamCreateFlagUseExtendedData = 0x40
};
enum {
    kFSEventStreamEventFlagNone = 0,
    kFSEventStreamEventFlagMustScanSubDirs = 1,
    kFSEventStreamEventFlagUserDropped = 2,
    kFSEventStreamEventFlagKernelDropped = 4,
    kFSEventStreamEventFlagEventIdsWrapped = 8,
    kFSEventStreamEventFlagHistoryDone = 0x10,
    kFSEventStreamEventFlagRootChanged = 0x20,
    kFSEventStreamEventFlagMount = 0x40,
    kFSEventStreamEventFlagUnmount = 0x80,
    kFSEventStreamEventFlagItemCreated = 0x100,
    kFSEventStreamEventFlagItemRemoved = 0x200,
    kFSEventStreamEventFlagItemInodeMetaMod = 0x400,
    kFSEventStreamEventFlagItemRenamed = 0x800,
    kFSEventStreamEventFlagItemModified = 0x1000,
    kFSEventStreamEventFlagItemFinderInfoMod = 0x2000,
    kFSEventStreamEventFlagItemChangeOwner = 0x4000,
    kFSEventStreamEventFlagItemXattrMod = 0x8000,
    kFSEventStreamEventFlagItemIsFile = 0x10000,
    kFSEventStreamEventFlagItemIsDir = 0x20000,
    kFSEventStreamEventFlagItemIsSymlink = 0x40000,
    kFSEventStreamEventFlagOwnEvent = 0x80000,
    kFSEventStreamEventFlagItemIsHardlink = 0x100000,
    kFSEventStreamEventFlagItemIsLastHardlink = 0x200000,
    kFSEventStreamEventFlagItemCloned = 0x400000
};

typedef struct {
    CFIndex version;
    void *info;
    const void *(*retain)(const void *);
    void (*release)(const void *);
    CFStringRef (*copyDescription)(const void *);
} FSEventStreamContext;
typedef void (*FSEventStreamCallback)(ConstFSEventStreamRef, void *, size_t, void *,
                                      const FSEventStreamEventFlags *, const FSEventStreamEventId *);

FSEventStreamRef FSEventStreamCreate(CFAllocatorRef, FSEventStreamCallback, FSEventStreamContext *,
                                     CFArrayRef, FSEventStreamEventId, CFTimeInterval, FSEventStreamCreateFlags);
/* Device-relative creation returns NULL in Alchemy. */
FSEventStreamRef FSEventStreamCreateRelativeToDevice(CFAllocatorRef, FSEventStreamCallback, FSEventStreamContext *,
                                                     dev_t, CFArrayRef, FSEventStreamEventId, CFTimeInterval,
                                                     FSEventStreamCreateFlags);
void FSEventStreamRetain(FSEventStreamRef);
void FSEventStreamRelease(FSEventStreamRef);
void FSEventStreamScheduleWithRunLoop(FSEventStreamRef, CFRunLoopRef, CFRunLoopMode);
void FSEventStreamUnscheduleFromRunLoop(FSEventStreamRef, CFRunLoopRef, CFRunLoopMode);
void FSEventStreamSetDispatchQueue(FSEventStreamRef, dispatch_queue_t);
Boolean FSEventStreamStart(FSEventStreamRef);
void FSEventStreamStop(FSEventStreamRef);
void FSEventStreamInvalidate(FSEventStreamRef);
FSEventStreamEventId FSEventStreamFlushAsync(FSEventStreamRef);
void FSEventStreamFlushSync(FSEventStreamRef);
FSEventStreamEventId FSEventStreamGetLatestEventId(ConstFSEventStreamRef);
dev_t FSEventStreamGetDeviceBeingWatched(ConstFSEventStreamRef);
CFArrayRef FSEventStreamCopyPathsBeingWatched(ConstFSEventStreamRef);
Boolean FSEventStreamSetExclusionPaths(FSEventStreamRef, CFArrayRef);
CFStringRef FSEventStreamCopyDescription(ConstFSEventStreamRef);
void FSEventStreamShow(ConstFSEventStreamRef);
FSEventStreamEventId FSEventsGetCurrentEventId(void);
FSEventStreamEventId FSEventsGetLastEventIdForDeviceBeforeTime(dev_t, CFAbsoluteTime);

#ifdef __cplusplus
}
#endif
#endif
