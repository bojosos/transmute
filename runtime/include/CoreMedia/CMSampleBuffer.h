#ifndef ALCHEMY_CM_SAMPLE_BUFFER_H
#define ALCHEMY_CM_SAMPLE_BUFFER_H
#include "CMBlockBuffer.h"
#include "CMFormatDescription.h"
#include "CMTime.h"

typedef struct opaqueCMSampleBuffer *CMSampleBufferRef;
typedef struct {
    CMTime duration, presentationTimeStamp, decodeTimeStamp;
} CMSampleTimingInfo;
#ifdef __cplusplus
extern "C" {
#endif
CFTypeID CMSampleBufferGetTypeID(void);
OSStatus CMSampleBufferCreateReady(CFAllocatorRef, CMBlockBufferRef, CMFormatDescriptionRef,
    CMItemCount numSamples, CMItemCount timingCount, const CMSampleTimingInfo *timings,
    CMItemCount sizeCount, const size_t *sizes, CMSampleBufferRef *out);
OSStatus CMSampleBufferCreateReadyWithImageBuffer(CFAllocatorRef, CVImageBufferRef,
    CMVideoFormatDescriptionRef, const CMSampleTimingInfo *, CMSampleBufferRef *);
OSStatus CMSampleBufferCreateCopy(CFAllocatorRef, CMSampleBufferRef, CMSampleBufferRef *);
OSStatus CMSampleBufferCreateCopyWithNewTiming(CFAllocatorRef, CMSampleBufferRef,
    CMItemCount, const CMSampleTimingInfo *, CMSampleBufferRef *);
Boolean CMSampleBufferDataIsReady(CMSampleBufferRef);
Boolean CMSampleBufferIsValid(CMSampleBufferRef);
OSStatus CMSampleBufferInvalidate(CMSampleBufferRef);
CMFormatDescriptionRef CMSampleBufferGetFormatDescription(CMSampleBufferRef);
CVImageBufferRef CMSampleBufferGetImageBuffer(CMSampleBufferRef);
CMBlockBufferRef CMSampleBufferGetDataBuffer(CMSampleBufferRef);
CMItemCount CMSampleBufferGetNumSamples(CMSampleBufferRef);
size_t CMSampleBufferGetSampleSize(CMSampleBufferRef, CMItemIndex);
size_t CMSampleBufferGetTotalSampleSize(CMSampleBufferRef);
CMTime CMSampleBufferGetDuration(CMSampleBufferRef);
CMTime CMSampleBufferGetPresentationTimeStamp(CMSampleBufferRef);
CMTime CMSampleBufferGetDecodeTimeStamp(CMSampleBufferRef);
CMTime CMSampleBufferGetOutputDuration(CMSampleBufferRef);
CMTime CMSampleBufferGetOutputPresentationTimeStamp(CMSampleBufferRef);
OSStatus CMSampleBufferSetOutputPresentationTimeStamp(CMSampleBufferRef, CMTime);
OSStatus CMSampleBufferGetSampleTimingInfo(CMSampleBufferRef, CMItemIndex, CMSampleTimingInfo *);
OSStatus CMSampleBufferGetSampleTimingInfoArray(CMSampleBufferRef, CMItemCount, CMSampleTimingInfo *, CMItemCount *);
OSStatus CMSampleBufferGetSampleSizeArray(CMSampleBufferRef, CMItemCount, size_t *, CMItemCount *);
CFArrayRef CMSampleBufferGetSampleAttachmentsArray(CMSampleBufferRef, Boolean);
#ifdef __cplusplus
}
#endif
#endif
