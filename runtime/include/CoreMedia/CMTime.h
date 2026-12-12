#ifndef ALCHEMY_CM_TIME_H
#define ALCHEMY_CM_TIME_H
#include "CMBase.h"

typedef int64_t CMTimeValue;
typedef int32_t CMTimeScale;
typedef int64_t CMTimeEpoch;
typedef uint32_t CMTimeFlags;
typedef struct {
    CMTimeValue value;
    CMTimeScale timescale;
    CMTimeFlags flags;
    CMTimeEpoch epoch;
} CMTime;
enum {
    kCMTimeMaxTimescale = INT32_MAX,
    kCMTimeFlags_Valid = 1,
    kCMTimeFlags_HasBeenRounded = 2,
    kCMTimeFlags_PositiveInfinity = 4,
    kCMTimeFlags_NegativeInfinity = 8,
    kCMTimeFlags_Indefinite = 16,
    kCMTimeFlags_ImpliedValueFlagsMask = 4 | 8 | 16
};
typedef uint32_t CMTimeRoundingMethod;
enum {
    kCMTimeRoundingMethod_RoundHalfAwayFromZero = 1,
    kCMTimeRoundingMethod_RoundTowardZero = 2,
    kCMTimeRoundingMethod_RoundAwayFromZero = 3,
    kCMTimeRoundingMethod_QuickTime = 4,
    kCMTimeRoundingMethod_RoundTowardPositiveInfinity = 5,
    kCMTimeRoundingMethod_RoundTowardNegativeInfinity = 6,
    kCMTimeRoundingMethod_Default = kCMTimeRoundingMethod_RoundHalfAwayFromZero
};
#define CMTIME_IS_VALID(t) (((t).flags & kCMTimeFlags_Valid) != 0)
#define CMTIME_IS_INVALID(t) (!CMTIME_IS_VALID(t))
#define CMTIME_IS_NUMERIC(t) (((t).flags & (kCMTimeFlags_Valid | kCMTimeFlags_ImpliedValueFlagsMask)) == kCMTimeFlags_Valid)
#define CMTIME_HAS_BEEN_ROUNDED(t) (((t).flags & kCMTimeFlags_HasBeenRounded) != 0)
#define CMTIME_IS_INDEFINITE(t) (CMTIME_IS_VALID(t) && ((t).flags & kCMTimeFlags_Indefinite) != 0)
#define CMTIME_IS_POSITIVE_INFINITY(t) (CMTIME_IS_VALID(t) && ((t).flags & kCMTimeFlags_PositiveInfinity) != 0)
#define CMTIME_IS_NEGATIVE_INFINITY(t) (CMTIME_IS_VALID(t) && ((t).flags & kCMTimeFlags_NegativeInfinity) != 0)
#define CMTIME_COMPARE_INLINE(a, op, b) (CMTimeCompare((a), (b)) op 0)

#ifdef __cplusplus
extern "C" {
#endif
extern const CMTime kCMTimeZero, kCMTimeInvalid, kCMTimeIndefinite, kCMTimePositiveInfinity, kCMTimeNegativeInfinity;
extern const CFStringRef kCMTimeValueKey, kCMTimeScaleKey, kCMTimeFlagsKey, kCMTimeEpochKey;
CMTime CMTimeMake(CMTimeValue, CMTimeScale);
CMTime CMTimeMakeWithEpoch(CMTimeValue, CMTimeScale, CMTimeEpoch);
CMTime CMTimeMakeWithSeconds(Float64, CMTimeScale);
Float64 CMTimeGetSeconds(CMTime);
int32_t CMTimeCompare(CMTime, CMTime);
CMTime CMTimeConvertScale(CMTime, CMTimeScale, CMTimeRoundingMethod);
CMTime CMTimeAdd(CMTime, CMTime);
CMTime CMTimeSubtract(CMTime, CMTime);
CMTime CMTimeMultiply(CMTime, int32_t);
CMTime CMTimeMultiplyByFloat64(CMTime, Float64);
CMTime CMTimeMultiplyByRatio(CMTime, int32_t, int32_t);
CMTime CMTimeMinimum(CMTime, CMTime);
CMTime CMTimeMaximum(CMTime, CMTime);
CMTime CMTimeAbsoluteValue(CMTime);
CFDictionaryRef CMTimeCopyAsDictionary(CMTime, CFAllocatorRef);
CMTime CMTimeMakeFromDictionary(CFDictionaryRef);
CFStringRef CMTimeCopyDescription(CFAllocatorRef, CMTime);
void CMTimeShow(CMTime);
#ifdef __cplusplus
}
#endif
#endif
