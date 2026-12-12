#ifndef ALCHEMY_CM_BLOCK_BUFFER_H
#define ALCHEMY_CM_BLOCK_BUFFER_H
#include "CMBase.h"

typedef struct OpaqueCMBlockBuffer *CMBlockBufferRef;
typedef uint32_t CMBlockBufferFlags;
typedef struct {
    uint32_t version;
    void *(*AllocateBlock)(void *, size_t);
    void (*FreeBlock)(void *, void *, size_t);
    void *refCon;
} CMBlockBufferCustomBlockSource;
enum {
    kCMBlockBufferNoErr = 0, kCMBlockBufferAssureMemoryNowFlag = 1,
    kCMBlockBufferAlwaysCopyDataFlag = 2, kCMBlockBufferDontOptimizeDepthFlag = 4,
    kCMBlockBufferPermitEmptyReferenceFlag = 8
};
#ifdef __cplusplus
extern "C" {
#endif
CFTypeID CMBlockBufferGetTypeID(void);
OSStatus CMBlockBufferCreateEmpty(CFAllocatorRef, uint32_t, CMBlockBufferFlags, CMBlockBufferRef *);
OSStatus CMBlockBufferCreateWithMemoryBlock(CFAllocatorRef, void *, size_t, CFAllocatorRef,
    const CMBlockBufferCustomBlockSource *, size_t offset, size_t length, CMBlockBufferFlags, CMBlockBufferRef *);
OSStatus CMBlockBufferCreateWithBufferReference(CFAllocatorRef, CMBlockBufferRef, size_t, size_t,
                                                CMBlockBufferFlags, CMBlockBufferRef *);
OSStatus CMBlockBufferAppendMemoryBlock(CMBlockBufferRef, void *, size_t, CFAllocatorRef,
    const CMBlockBufferCustomBlockSource *, size_t offset, size_t length, CMBlockBufferFlags);
OSStatus CMBlockBufferAppendBufferReference(CMBlockBufferRef, CMBlockBufferRef, size_t, size_t, CMBlockBufferFlags);
OSStatus CMBlockBufferAssureBlockMemory(CMBlockBufferRef);
size_t CMBlockBufferGetDataLength(CMBlockBufferRef);
Boolean CMBlockBufferIsEmpty(CMBlockBufferRef);
Boolean CMBlockBufferIsRangeContiguous(CMBlockBufferRef, size_t, size_t);
OSStatus CMBlockBufferGetDataPointer(CMBlockBufferRef, size_t, size_t *, size_t *, char **);
OSStatus CMBlockBufferAccessDataBytes(CMBlockBufferRef, size_t, size_t, void *, char **);
OSStatus CMBlockBufferCopyDataBytes(CMBlockBufferRef, size_t, size_t, void *);
OSStatus CMBlockBufferReplaceDataBytes(const void *, CMBlockBufferRef, size_t, size_t);
OSStatus CMBlockBufferFillDataBytes(char, CMBlockBufferRef, size_t, size_t);
#ifdef __cplusplus
}
#endif
#endif
