#ifndef ALCHEMY_CM_TIME_RANGE_H
#define ALCHEMY_CM_TIME_RANGE_H
#include "CMTime.h"

typedef struct { CMTime start, duration; } CMTimeRange;
typedef struct { CMTimeRange source, target; } CMTimeMapping;
#define CMTIMERANGE_IS_VALID(r) (CMTIME_IS_VALID((r).start) && CMTIME_IS_VALID((r).duration) && \
    (r).duration.epoch == 0 && (r).duration.value >= 0)
#define CMTIMERANGE_IS_INVALID(r) (!CMTIMERANGE_IS_VALID(r))
#define CMTIMERANGE_IS_EMPTY(r) (CMTIMERANGE_IS_VALID(r) && CMTimeCompare((r).duration, kCMTimeZero) == 0)
#ifdef __cplusplus
extern "C" {
#endif
extern const CMTimeRange kCMTimeRangeZero, kCMTimeRangeInvalid;
extern const CFStringRef kCMTimeRangeStartKey, kCMTimeRangeDurationKey;
CMTimeRange CMTimeRangeMake(CMTime, CMTime);
CMTimeRange CMTimeRangeFromTimeToTime(CMTime, CMTime);
CMTime CMTimeRangeGetEnd(CMTimeRange);
Boolean CMTimeRangeContainsTime(CMTimeRange, CMTime);
Boolean CMTimeRangeContainsTimeRange(CMTimeRange, CMTimeRange);
Boolean CMTimeRangeEqual(CMTimeRange, CMTimeRange);
CMTimeRange CMTimeRangeGetIntersection(CMTimeRange, CMTimeRange);
CMTimeRange CMTimeRangeGetUnion(CMTimeRange, CMTimeRange);
CMTime CMTimeClampToRange(CMTime, CMTimeRange);
CMTime CMTimeFoldIntoRange(CMTime, CMTimeRange);
CMTime CMTimeMapTimeFromRangeToRange(CMTime, CMTimeRange, CMTimeRange);
CMTimeMapping CMTimeMappingMake(CMTimeRange, CMTimeRange);
CFDictionaryRef CMTimeRangeCopyAsDictionary(CMTimeRange, CFAllocatorRef);
CMTimeRange CMTimeRangeMakeFromDictionary(CFDictionaryRef);
CFStringRef CMTimeRangeCopyDescription(CFAllocatorRef, CMTimeRange);
void CMTimeRangeShow(CMTimeRange);
#ifdef __cplusplus
}
#endif
#endif
