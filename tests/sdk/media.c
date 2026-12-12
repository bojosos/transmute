#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(CMTime) == 24 && offsetof(CMTime, epoch) == 16, "CMTime ABI");
_Static_assert(sizeof(CMTimeRange) == 48 && sizeof(CMSampleTimingInfo) == 72, "timing ABI");

int main(void) {
    CMTime start = CMTimeMake(1, 3), duration = CMTimeMake(1, 6);
    CMTimeRange range = CMTimeRangeMake(start, duration);
    CMTime end = CMTimeRangeGetEnd(range);
    if (CMTimeGetSeconds(end) != 0.5 || !CMTimeRangeContainsTime(range, start) ||
        CMTimeRangeContainsTime(range, end)) return 1;
    CMTime small = CMTimeMakeWithEpoch(-1, 10, 7);
    CMTime scaled = CMTimeConvertScale(small, 3, kCMTimeRoundingMethod_QuickTime);
    if (scaled.value != -1 || scaled.epoch != 7 || !CMTIME_HAS_BEEN_ROUNDED(scaled) ||
        CMTimeConvertScale(small, 3, kCMTimeRoundingMethod_RoundTowardZero).value != 0) return 2;

    CVPixelBufferRef pixels;
    if (CVPixelBufferCreate(NULL, 5, 3, kCVPixelFormatType_32BGRA, NULL, &pixels) ||
        CVPixelBufferLockBaseAddress(pixels, 0)) return 3;
    size_t stride = CVPixelBufferGetBytesPerRow(pixels);
    unsigned char *base = CVPixelBufferGetBaseAddress(pixels);
    if (!base || stride < 20 || CVPixelBufferGetDataSize(pixels) < stride * 3) return 4;
    base[2 * stride + 19] = 217;
    if (CVPixelBufferUnlockBaseAddress(pixels, 0)) return 5;

    CMVideoFormatDescriptionRef format;
    if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, pixels, &format)) return 6;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(format);
    if (dims.width != 5 || dims.height != 3 || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video ||
        CMFormatDescriptionGetMediaSubType(format) != kCVPixelFormatType_32BGRA) return 7;
    CMSampleTimingInfo timing = {duration, start, kCMTimeInvalid};
    CMSampleBufferRef sample;
    if (CMSampleBufferCreateReadyWithImageBuffer(NULL, pixels, format, &timing, &sample)) return 8;
    CVPixelBufferRelease(pixels);
    CFRelease(format);
    if (!CMSampleBufferDataIsReady(sample) || CMSampleBufferGetNumSamples(sample) != 1 ||
        CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), start) ||
        CMTimeCompare(CMSampleBufferGetDuration(sample), duration)) return 9;
    CVImageBufferRef retained = CMSampleBufferGetImageBuffer(sample);
    if (!retained || CVPixelBufferLockBaseAddress(retained, kCVPixelBufferLock_ReadOnly)) return 10;
    base = CVPixelBufferGetBaseAddress(retained);
    if (!base || base[2 * stride + 19] != 217 ||
        CVPixelBufferUnlockBaseAddress(retained, kCVPixelBufferLock_ReadOnly)) return 11;
    CFRelease(sample);

    CMBlockBufferRef block;
    if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, 8, NULL, NULL, 0, 8,
                                           kCMBlockBufferAssureMemoryNowFlag, &block)) return 12;
    char copy[4];
    if (CMBlockBufferReplaceDataBytes("abcd", block, 2, 4) ||
        CMBlockBufferCopyDataBytes(block, 2, 4, copy) || memcmp(copy, "abcd", 4)) return 13;
    CFRelease(block);

    // At rate zero the anchor is deterministic regardless of host clock speed.
    CMTimebaseRef clock;
    if (CMTimebaseCreateWithSourceClock(NULL, CMClockGetHostTimeClock(), &clock) ||
        CMTimebaseSetRate(clock, 0) || CMTimebaseSetTime(clock, start)) return 14;
    if (CMTimebaseGetTimeWithTimeScale(clock, 4, kCMTimeRoundingMethod_RoundTowardPositiveInfinity).value != 2 ||
        CMTimebaseGetTimeWithTimeScale(clock, 4, kCMTimeRoundingMethod_RoundTowardZero).value != 1) return 15;
    CFRelease(clock);

    if (CVPixelBufferCreate(NULL, 8, 6, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &pixels) ||
        !CVPixelBufferIsPlanar(pixels) || CVPixelBufferGetPlaneCount(pixels) != 2 ||
        CVPixelBufferLockBaseAddress(pixels, 0)) return 16;
    if (CVPixelBufferGetWidthOfPlane(pixels, 1) != 4 || CVPixelBufferGetHeightOfPlane(pixels, 1) != 3 ||
        CVPixelBufferGetBytesPerRowOfPlane(pixels, 1) < 8 || !CVPixelBufferGetBaseAddressOfPlane(pixels, 1) ||
        CVPixelBufferUnlockBaseAddress(pixels, 0)) return 17;
    CVPixelBufferRelease(pixels);
    puts("SDK media passed");
    return 0;
}
