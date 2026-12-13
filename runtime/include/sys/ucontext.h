#ifndef ALCHEMY_SYS_UCONTEXT_H
#define ALCHEMY_SYS_UCONTEXT_H

#include <stddef.h>
#include <stdint.h>

typedef unsigned int sigset_t;
typedef struct sigaltstack { void *ss_sp; size_t ss_size; int ss_flags; } stack_t;

/* Darwin ARM64 register layout used by SA_SIGINFO and getcontext. */
struct __darwin_arm_exception_state64 {
    uint64_t __far;
    uint32_t __esr, __exception;
};
struct __darwin_arm_thread_state64 {
    uint64_t __x[29], __fp, __lr, __sp, __pc;
    uint32_t __cpsr, __pad;
};
struct __darwin_arm_neon_state64 {
    __uint128_t __v[32];
    uint32_t __fpsr, __fpcr;
};
struct __darwin_mcontext64 {
    struct __darwin_arm_exception_state64 __es;
    struct __darwin_arm_thread_state64 __ss;
    struct __darwin_arm_neon_state64 __ns;
};
typedef struct __darwin_mcontext64 *mcontext_t;
typedef struct __darwin_ucontext {
    int uc_onstack;
    sigset_t uc_sigmask;
    stack_t uc_stack;
    struct __darwin_ucontext *uc_link;
    size_t uc_mcsize;
    mcontext_t uc_mcontext;
#ifdef _XOPEN_SOURCE
    struct __darwin_mcontext64 __mcontext_data;
#endif
} ucontext_t;

#endif
