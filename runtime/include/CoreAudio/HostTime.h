#ifndef ALCHEMY_AUDIO_HOST_TIME_H
#define ALCHEMY_AUDIO_HOST_TIME_H
#include "../MacTypes.h"
#ifdef __cplusplus
extern "C" {
#endif
UInt64 AudioGetCurrentHostTime(void);
Float64 AudioGetHostClockFrequency(void);
UInt32 AudioGetHostClockMinimumTimeDelta(void);
UInt64 AudioConvertHostTimeToNanos(UInt64 ticks);
UInt64 AudioConvertNanosToHostTime(UInt64 nanoseconds);
#ifdef __cplusplus
}
#endif
#endif
