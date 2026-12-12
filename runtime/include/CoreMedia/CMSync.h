#ifndef ALCHEMY_CM_SYNC_H
#define ALCHEMY_CM_SYNC_H
#include "CMTime.h"

typedef struct OpaqueCMClock *CMClockRef;
typedef struct OpaqueCMTimebase *CMTimebaseRef;
#ifdef __cplusplus
extern "C" {
#endif
CFTypeID CMClockGetTypeID(void);
CMClockRef CMClockGetHostTimeClock(void);
CMTime CMClockGetTime(CMClockRef);
CMTime CMClockMakeHostTimeFromSystemUnits(uint64_t);
uint64_t CMClockConvertHostTimeToSystemUnits(CMTime);
CFTypeID CMTimebaseGetTypeID(void);
OSStatus CMTimebaseCreateWithSourceClock(CFAllocatorRef, CMClockRef, CMTimebaseRef *);
OSStatus CMTimebaseCreateWithSourceTimebase(CFAllocatorRef, CMTimebaseRef, CMTimebaseRef *);
CMTime CMTimebaseGetTime(CMTimebaseRef);
CMTime CMTimebaseGetTimeWithTimeScale(CMTimebaseRef, CMTimeScale, CMTimeRoundingMethod);
OSStatus CMTimebaseGetTimeAndRate(CMTimebaseRef, CMTime *, Float64 *);
OSStatus CMTimebaseSetTime(CMTimebaseRef, CMTime);
OSStatus CMTimebaseSetAnchorTime(CMTimebaseRef, CMTime, CMTime);
Float64 CMTimebaseGetRate(CMTimebaseRef);
Float64 CMTimebaseGetEffectiveRate(CMTimebaseRef);
OSStatus CMTimebaseSetRate(CMTimebaseRef, Float64);
OSStatus CMTimebaseSetRateAndAnchorTime(CMTimebaseRef, Float64, CMTime, CMTime);
#ifdef __cplusplus
}
#endif
#endif
