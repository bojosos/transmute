#ifndef ALCHEMY_CV_PIXEL_BUFFER_POOL_H
#define ALCHEMY_CV_PIXEL_BUFFER_POOL_H
#include "CVPixelBuffer.h"

typedef struct __CVPixelBufferPool *CVPixelBufferPoolRef;
typedef CVOptionFlags CVPixelBufferPoolFlushFlags;
enum { kCVPixelBufferPoolFlushExcessBuffers = 1 };
#ifdef __cplusplus
extern "C" {
#endif
extern const CFStringRef kCVPixelBufferPoolMinimumBufferCountKey, kCVPixelBufferPoolMaximumBufferAgeKey;
extern const CFStringRef kCVPixelBufferPoolAllocationThresholdKey;
CFTypeID CVPixelBufferPoolGetTypeID(void);
CVReturn CVPixelBufferPoolCreate(CFAllocatorRef, CFDictionaryRef, CFDictionaryRef, CVPixelBufferPoolRef *);
CVPixelBufferPoolRef CVPixelBufferPoolRetain(CVPixelBufferPoolRef);
void CVPixelBufferPoolRelease(CVPixelBufferPoolRef);
CFDictionaryRef CVPixelBufferPoolGetAttributes(CVPixelBufferPoolRef);
CFDictionaryRef CVPixelBufferPoolGetPixelBufferAttributes(CVPixelBufferPoolRef);
CVReturn CVPixelBufferPoolCreatePixelBuffer(CFAllocatorRef, CVPixelBufferPoolRef, CVPixelBufferRef *);
CVReturn CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(CFAllocatorRef, CVPixelBufferPoolRef,
                                                            CFDictionaryRef, CVPixelBufferRef *);
void CVPixelBufferPoolFlush(CVPixelBufferPoolRef, CVPixelBufferPoolFlushFlags);
#ifdef __cplusplus
}
#endif
#endif
