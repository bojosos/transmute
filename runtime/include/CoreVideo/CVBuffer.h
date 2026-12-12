#ifndef ALCHEMY_CV_BUFFER_H
#define ALCHEMY_CV_BUFFER_H
#include "CVBase.h"

typedef struct __CVBuffer *CVBufferRef;
typedef uint32_t CVAttachmentMode;
enum { kCVAttachmentMode_ShouldNotPropagate = 0, kCVAttachmentMode_ShouldPropagate = 1 };
#ifdef __cplusplus
extern "C" {
#endif
CVBufferRef CVBufferRetain(CVBufferRef);
void CVBufferRelease(CVBufferRef);
void CVBufferSetAttachment(CVBufferRef, CFStringRef, CFTypeRef, CVAttachmentMode);
void CVBufferSetAttachments(CVBufferRef, CFDictionaryRef, CVAttachmentMode);
CFTypeRef CVBufferGetAttachment(CVBufferRef, CFStringRef, CVAttachmentMode *);
CFTypeRef CVBufferCopyAttachment(CVBufferRef, CFStringRef, CVAttachmentMode *);
CFDictionaryRef CVBufferGetAttachments(CVBufferRef, CVAttachmentMode);
CFDictionaryRef CVBufferCopyAttachments(CVBufferRef, CVAttachmentMode);
void CVBufferRemoveAttachment(CVBufferRef, CFStringRef);
void CVBufferRemoveAllAttachments(CVBufferRef);
void CVBufferPropagateAttachments(CVBufferRef, CVBufferRef);
#ifdef __cplusplus
}
#endif
#endif
