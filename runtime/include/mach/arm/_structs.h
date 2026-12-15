#ifndef ALCHEMY_MACH_ARM_STRUCTS_H
#define ALCHEMY_MACH_ARM_STRUCTS_H
#include <stdint.h>

/* The non-arm64e register image is shared by Mach and signal contexts. */
struct __darwin_arm_thread_state64 {
    uint64_t __x[29], __fp, __lr, __sp, __pc;
    uint32_t __cpsr, __pad;
};
#endif
