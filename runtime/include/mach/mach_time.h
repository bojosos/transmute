#ifndef ALCHEMY_MACH_TIME_H
#define ALCHEMY_MACH_TIME_H
#include <stdint.h>
#include "kern_return.h"
typedef struct mach_timebase_info {
    uint32_t numer, denom;
} mach_timebase_info_data_t, *mach_timebase_info_t;
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t mach_timebase_info(mach_timebase_info_t);
uint64_t mach_absolute_time(void);
uint64_t mach_continuous_time(void);
uint64_t mach_approximate_time(void);
uint64_t mach_continuous_approximate_time(void);
kern_return_t mach_wait_until(uint64_t deadline);
#ifdef __cplusplus
}
#endif
#endif
