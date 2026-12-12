#ifndef ALCHEMY_CM_FORMAT_DESCRIPTION_H
#define ALCHEMY_CM_FORMAT_DESCRIPTION_H
#include "CMBase.h"
#include "../CoreVideo/CVImageBuffer.h"

typedef const struct opaqueCMFormatDescription *CMFormatDescriptionRef;
typedef CMFormatDescriptionRef CMVideoFormatDescriptionRef;
typedef struct { int32_t width, height; } CMVideoDimensions;
#ifdef __cplusplus
extern "C" {
#endif
CFTypeID CMFormatDescriptionGetTypeID(void);
OSStatus CMFormatDescriptionCreate(CFAllocatorRef, CMMediaType, FourCharCode, CFDictionaryRef, CMFormatDescriptionRef *);
CMMediaType CMFormatDescriptionGetMediaType(CMFormatDescriptionRef);
FourCharCode CMFormatDescriptionGetMediaSubType(CMFormatDescriptionRef);
CFDictionaryRef CMFormatDescriptionGetExtensions(CMFormatDescriptionRef);
CFPropertyListRef CMFormatDescriptionGetExtension(CMFormatDescriptionRef, CFStringRef);
Boolean CMFormatDescriptionEqual(CMFormatDescriptionRef, CMFormatDescriptionRef);
OSStatus CMVideoFormatDescriptionCreate(CFAllocatorRef, CMVideoCodecType, int32_t width, int32_t height,
                                         CFDictionaryRef, CMVideoFormatDescriptionRef *);
OSStatus CMVideoFormatDescriptionCreateForImageBuffer(CFAllocatorRef, CVImageBufferRef, CMVideoFormatDescriptionRef *);
CMVideoDimensions CMVideoFormatDescriptionGetDimensions(CMVideoFormatDescriptionRef);
Boolean CMVideoFormatDescriptionMatchesImageBuffer(CMVideoFormatDescriptionRef, CVImageBufferRef);
CGRect CMVideoFormatDescriptionGetCleanAperture(CMVideoFormatDescriptionRef, Boolean);
CGSize CMVideoFormatDescriptionGetPresentationDimensions(CMVideoFormatDescriptionRef, Boolean, Boolean);
#ifdef __cplusplus
}
#endif
#endif
