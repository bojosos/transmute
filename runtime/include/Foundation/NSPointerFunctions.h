#ifndef ALCHEMY_NSPOINTERFUNCTIONS_H
#define ALCHEMY_NSPOINTERFUNCTIONS_H
#include "NSObjCRuntime.h"

/* Options understood by the pointer collections. */
typedef NSUInteger NSPointerFunctionsOptions;
enum {
    NSPointerFunctionsStrongMemory = 0,
    NSPointerFunctionsZeroingWeakMemory = 1,
    NSPointerFunctionsOpaqueMemory = 2,
    NSPointerFunctionsWeakMemory = 5,
    NSPointerFunctionsObjectPersonality = 0,
    NSPointerFunctionsOpaquePersonality = 1 << 8,
    NSPointerFunctionsObjectPointerPersonality = 2 << 8,
    NSPointerFunctionsIntegerPersonality = 5 << 8,
    NSPointerFunctionsCopyIn = 1 << 16
};
#endif
