#ifndef ALCHEMY_VIDEO_TOOLBOX_H
#define ALCHEMY_VIDEO_TOOLBOX_H
/* Project-authored declarations for Alchemy's VideoToolbox framework. */
#include <stdbool.h>
#include <stdint.h>
#include "../MacTypes.h"
#include "../CoreFoundation/CoreFoundation.h"
#include "../CoreGraphics/CGImage.h"
#include "../CoreMedia/CoreMedia.h"
#include "../CoreVideo/CoreVideo.h"

typedef CFTypeRef VTSessionRef;
typedef struct OpaqueVTDecompressionSession *VTDecompressionSessionRef;
typedef struct OpaqueVTCompressionSession *VTCompressionSessionRef;
typedef struct OpaqueVTPixelTransferSession *VTPixelTransferSessionRef;
typedef struct OpaqueVTPixelRotationSession *VTPixelRotationSessionRef;
typedef struct OpaqueVTMultiPassStorage *VTMultiPassStorageRef;

typedef uint32_t VTDecodeFrameFlags;
typedef uint32_t VTDecodeInfoFlags;
typedef uint32_t VTEncodeInfoFlags;
typedef uint32_t VTCompressionSessionOptionFlags;

enum {
    kVTPropertyNotSupportedErr = -12900,
    kVTPropertyReadOnlyErr = -12901,
    kVTParameterErr = -12902,
    kVTInvalidSessionErr = -12903,
    kVTAllocationFailedErr = -12904,
    kVTPixelTransferNotSupportedErr = -12905,
    kVTCouldNotFindVideoDecoderErr = -12906,
    kVTCouldNotCreateInstanceErr = -12907,
    kVTCouldNotFindVideoEncoderErr = -12908,
    kVTVideoDecoderBadDataErr = -12909,
    kVTVideoDecoderUnsupportedDataFormatErr = -12910,
    kVTVideoDecoderMalfunctionErr = -12911,
    kVTVideoEncoderMalfunctionErr = -12912
};

enum {
    kVTDecodeFrame_EnableAsynchronousDecompression = 1U << 0,
    kVTDecodeFrame_DoNotOutputFrame = 1U << 1,
    kVTDecodeFrame_1xRealTimePlayback = 1U << 2,
    kVTDecodeFrame_EnableTemporalProcessing = 1U << 3
};

enum {
    kVTDecodeInfo_Asynchronous = 1U << 0,
    kVTDecodeInfo_FrameDropped = 1U << 1,
    kVTDecodeInfo_ImageBufferModifiable = 1U << 2
};

enum {
    kVTEncodeInfo_Asynchronous = 1U << 0,
    kVTEncodeInfo_FrameDropped = 1U << 1
};

typedef void (*VTDecompressionOutputCallback)(
    void *decompressionOutputRefCon,
    void *sourceFrameRefCon,
    OSStatus status,
    VTDecodeInfoFlags infoFlags,
    CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp,
    CMTime presentationDuration);

typedef struct VTDecompressionOutputCallbackRecord {
    VTDecompressionOutputCallback decompressionOutputCallback;
    void *decompressionOutputRefCon;
} VTDecompressionOutputCallbackRecord;

typedef void (*VTCompressionOutputCallback)(
    void *outputCallbackRefCon,
    void *sourceFrameRefCon,
    OSStatus status,
    VTEncodeInfoFlags infoFlags,
    CMSampleBufferRef sampleBuffer);

#ifdef __BLOCKS__
typedef void (^VTDecompressionOutputHandler)(
    OSStatus status,
    VTDecodeInfoFlags infoFlags,
    CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp,
    CMTime presentationDuration);

typedef void (^VTCompressionOutputHandler)(
    OSStatus status,
    VTEncodeInfoFlags infoFlags,
    CMSampleBufferRef sampleBuffer);
#endif

#ifdef __cplusplus
extern "C" {
#endif

Boolean VTIsHardwareDecodeSupported(CMVideoCodecType codecType);
Boolean VTIsStereoMVHEVCDecodeSupported(void);
Boolean VTIsStereoMVHEVCEncodeSupported(void);
void VTRegisterSupplementalVideoDecoderIfAvailable(CMVideoCodecType codecType);
void VTRegisterProfessionalVideoWorkflowVideoDecoders(void);
void VTRegisterProfessionalVideoWorkflowVideoEncoders(void);

OSStatus VTSessionSetProperty(VTSessionRef session, CFStringRef propertyKey, CFTypeRef propertyValue);
OSStatus VTSessionCopyProperty(VTSessionRef session, CFStringRef propertyKey, CFAllocatorRef allocator, void *propertyValueOut);
OSStatus VTSessionSetProperties(VTSessionRef session, CFDictionaryRef propertyDictionary);
OSStatus VTSessionCopySupportedPropertyDictionary(VTSessionRef session, CFDictionaryRef *supportedPropertyDictionaryOut);

CFTypeID VTDecompressionSessionGetTypeID(void);
OSStatus VTDecompressionSessionCreate(
    CFAllocatorRef allocator,
    CMVideoFormatDescriptionRef videoFormatDescription,
    CFDictionaryRef videoDecoderSpecification,
    CFDictionaryRef destinationImageBufferAttributes,
    const VTDecompressionOutputCallbackRecord *outputCallback,
    VTDecompressionSessionRef *decompressionSessionOut);
OSStatus VTDecompressionSessionDecodeFrame(
    VTDecompressionSessionRef session,
    CMSampleBufferRef sampleBuffer,
    VTDecodeFrameFlags decodeFlags,
    void *sourceFrameRefCon,
    VTDecodeInfoFlags *infoFlagsOut);
#ifdef __BLOCKS__
OSStatus VTDecompressionSessionDecodeFrameWithOutputHandler(
    VTDecompressionSessionRef session,
    CMSampleBufferRef sampleBuffer,
    VTDecodeFrameFlags decodeFlags,
    VTDecodeInfoFlags *infoFlagsOut,
    VTDecompressionOutputHandler outputHandler);
#endif
OSStatus VTDecompressionSessionFinishDelayedFrames(VTDecompressionSessionRef session);
OSStatus VTDecompressionSessionWaitForAsynchronousFrames(VTDecompressionSessionRef session);
void VTDecompressionSessionInvalidate(VTDecompressionSessionRef session);
Boolean VTDecompressionSessionCanAcceptFormatDescription(VTDecompressionSessionRef session, CMFormatDescriptionRef newFormatDesc);

CFTypeID VTCompressionSessionGetTypeID(void);
OSStatus VTCompressionSessionCreate(
    CFAllocatorRef allocator,
    int32_t width,
    int32_t height,
    CMVideoCodecType codecType,
    CFDictionaryRef encoderSpecification,
    CFDictionaryRef sourceImageBufferAttributes,
    CFAllocatorRef compressedDataAllocator,
    VTCompressionOutputCallback outputCallback,
    void *outputCallbackRefCon,
    VTCompressionSessionRef *compressionSessionOut);
OSStatus VTCompressionSessionPrepareToEncodeFrames(VTCompressionSessionRef session);
OSStatus VTCompressionSessionEncodeFrame(
    VTCompressionSessionRef session,
    CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp,
    CMTime duration,
    CFDictionaryRef frameProperties,
    void *sourceFrameRefCon,
    VTEncodeInfoFlags *infoFlagsOut);
#ifdef __BLOCKS__
OSStatus VTCompressionSessionEncodeFrameWithOutputHandler(
    VTCompressionSessionRef session,
    CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp,
    CMTime duration,
    CFDictionaryRef frameProperties,
    VTEncodeInfoFlags *infoFlagsOut,
    VTCompressionOutputHandler outputHandler);
#endif
OSStatus VTCompressionSessionCompleteFrames(VTCompressionSessionRef session, CMTime completeUntilPresentationTimeStamp);
void VTCompressionSessionInvalidate(VTCompressionSessionRef session);
CVPixelBufferPoolRef VTCompressionSessionGetPixelBufferPool(VTCompressionSessionRef session);
OSStatus VTCopyVideoEncoderList(CFDictionaryRef options, CFArrayRef *listOfVideoEncodersOut);
OSStatus VTCopySupportedPropertyDictionaryForEncoder(
    int32_t width,
    int32_t height,
    CMVideoCodecType codecType,
    CFDictionaryRef encoderSpecification,
    CFStringRef *encoderIDOut,
    CFDictionaryRef *supportedPropertiesOut);

OSStatus VTPixelTransferSessionCreate(CFAllocatorRef allocator, VTPixelTransferSessionRef *pixelTransferSessionOut);
OSStatus VTPixelTransferSessionTransferImage(VTPixelTransferSessionRef session, CVPixelBufferRef sourceBuffer, CVPixelBufferRef destinationBuffer);
void VTPixelTransferSessionInvalidate(VTPixelTransferSessionRef session);
OSStatus VTPixelRotationSessionCreate(CFAllocatorRef allocator, VTPixelRotationSessionRef *pixelRotationSessionOut);
OSStatus VTPixelRotationSessionRotateImage(VTPixelRotationSessionRef session, CVPixelBufferRef sourceBuffer, CVPixelBufferRef destinationBuffer);
void VTPixelRotationSessionInvalidate(VTPixelRotationSessionRef session);
OSStatus VTCreateCGImageFromCVPixelBuffer(CVPixelBufferRef pixelBuffer, CFDictionaryRef options, CGImageRef *imageOut);

extern const CFStringRef kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder;
extern const CFStringRef kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder;
extern const CFStringRef kVTVideoDecoderSpecification_RequiredDecoderGPURegistryID;
extern const CFStringRef kVTDecompressionPropertyKey_RealTime;
extern const CFStringRef kVTDecompressionPropertyKey_ThreadCount;
extern const CFStringRef kVTDecompressionPropertyKey_MaximizePowerEfficiency;
extern const CFStringRef kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;

extern const CFStringRef kVTVideoEncoderSpecification_EncoderID;
extern const CFStringRef kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder;
extern const CFStringRef kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder;
extern const CFStringRef kVTVideoEncoderSpecification_RequiredEncoderGPURegistryID;
extern const CFStringRef kVTCompressionPropertyKey_AllowFrameReordering;
extern const CFStringRef kVTCompressionPropertyKey_AllowTemporalCompression;
extern const CFStringRef kVTCompressionPropertyKey_AverageBitRate;
extern const CFStringRef kVTCompressionPropertyKey_DataRateLimits;
extern const CFStringRef kVTCompressionPropertyKey_ExpectedFrameRate;
extern const CFStringRef kVTCompressionPropertyKey_MaxKeyFrameInterval;
extern const CFStringRef kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration;
extern const CFStringRef kVTCompressionPropertyKey_ProfileLevel;
extern const CFStringRef kVTCompressionPropertyKey_RealTime;
extern const CFStringRef kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder;
extern const CFStringRef kVTEncodeFrameOptionKey_ForceKeyFrame;

extern const CFStringRef kVTProfileLevel_H264_Baseline_AutoLevel;
extern const CFStringRef kVTProfileLevel_H264_Main_AutoLevel;
extern const CFStringRef kVTProfileLevel_H264_High_AutoLevel;
extern const CFStringRef kVTProfileLevel_HEVC_Main_AutoLevel;
extern const CFStringRef kVTProfileLevel_HEVC_Main10_AutoLevel;

extern const CFStringRef kVTVideoEncoderList_CodecType;
extern const CFStringRef kVTVideoEncoderList_EncoderID;
extern const CFStringRef kVTVideoEncoderList_CodecName;
extern const CFStringRef kVTVideoEncoderList_EncoderName;
extern const CFStringRef kVTVideoEncoderList_DisplayName;
extern const CFStringRef kVTVideoEncoderList_IsHardwareAccelerated;

#ifdef __cplusplus
}
#endif
#endif
