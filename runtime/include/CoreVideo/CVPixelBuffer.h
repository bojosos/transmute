#ifndef ALCHEMY_CV_PIXEL_BUFFER_H
#define ALCHEMY_CV_PIXEL_BUFFER_H
#include "CVImageBuffer.h"

typedef CVImageBufferRef CVPixelBufferRef;
typedef CVOptionFlags CVPixelBufferLockFlags;
typedef void (*CVPixelBufferReleaseBytesCallback)(void *refCon, const void *baseAddress);
enum { kCVPixelBufferLock_ReadOnly = 1 };
enum {
    kCVPixelFormatType_32ARGB = 32,
    kCVPixelFormatType_32BGRA = 0x42475241,
    kCVPixelFormatType_32RGBA = 0x52474241,
    kCVPixelFormatType_32ABGR = 0x41424752,
    kCVPixelFormatType_OneComponent8 = 0x4c303038,
    kCVPixelFormatType_OneComponent16Half = 0x4c303068,
    kCVPixelFormatType_OneComponent32Float = 0x4c303066,
    kCVPixelFormatType_422YpCbCr8 = 0x32767579,
    kCVPixelFormatType_420YpCbCr8Planar = 0x79343230,
    kCVPixelFormatType_420YpCbCr8PlanarFullRange = 0x66343230,
    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange = 0x34323076,
    kCVPixelFormatType_420YpCbCr8BiPlanarFullRange = 0x34323066,
    kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange = 0x78343230,
    kCVPixelFormatType_420YpCbCr10BiPlanarFullRange = 0x78663230
};

#ifdef __cplusplus
extern "C" {
#endif
extern const CFStringRef kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey;
extern const CFStringRef kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferPlaneAlignmentKey;
extern const CFStringRef kCVPixelBufferCGImageCompatibilityKey, kCVPixelBufferCGBitmapContextCompatibilityKey;
extern const CFStringRef kCVPixelBufferIOSurfacePropertiesKey, kCVPixelBufferMetalCompatibilityKey;
CFTypeID CVPixelBufferGetTypeID(void);
CVReturn CVPixelBufferCreate(CFAllocatorRef, size_t width, size_t height, OSType format,
                             CFDictionaryRef attributes, CVPixelBufferRef *out);
CVReturn CVPixelBufferCreateWithBytes(CFAllocatorRef, size_t width, size_t height, OSType format,
    void *base, size_t rowBytes, CVPixelBufferReleaseBytesCallback, void *refCon,
    CFDictionaryRef attributes, CVPixelBufferRef *out);
CVPixelBufferRef CVPixelBufferRetain(CVPixelBufferRef);
void CVPixelBufferRelease(CVPixelBufferRef);
CVReturn CVPixelBufferLockBaseAddress(CVPixelBufferRef, CVPixelBufferLockFlags);
CVReturn CVPixelBufferUnlockBaseAddress(CVPixelBufferRef, CVPixelBufferLockFlags);
void *CVPixelBufferGetBaseAddress(CVPixelBufferRef);
size_t CVPixelBufferGetWidth(CVPixelBufferRef);
size_t CVPixelBufferGetHeight(CVPixelBufferRef);
size_t CVPixelBufferGetBytesPerRow(CVPixelBufferRef);
size_t CVPixelBufferGetDataSize(CVPixelBufferRef);
OSType CVPixelBufferGetPixelFormatType(CVPixelBufferRef);
Boolean CVPixelBufferIsPlanar(CVPixelBufferRef);
size_t CVPixelBufferGetPlaneCount(CVPixelBufferRef);
void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetWidthOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetHeightOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef, size_t);
void CVPixelBufferGetExtendedPixels(CVPixelBufferRef, size_t *, size_t *, size_t *, size_t *);
CVReturn CVPixelBufferFillExtendedPixels(CVPixelBufferRef);
CFDictionaryRef CVPixelBufferCopyCreationAttributes(CVPixelBufferRef);
#ifdef __cplusplus
}
#endif
#endif
