#ifndef ALCHEMY_MACH_TIME_VALUE_H
#define ALCHEMY_MACH_TIME_VALUE_H
#include "vm_types.h"

typedef struct time_value {
    integer_t seconds, microseconds;
} time_value_t;
#define TIME_MICROS_MAX 1000000

#endif
