#ifndef ALCHEMY_PTHREAD_PRIVATE_H
#define ALCHEMY_PTHREAD_PRIVATE_H
#include <pthread.h>
#ifdef __cplusplus
extern "C" {
#endif
int pthread_self_is_exiting_np(void);
uint64_t __thread_selfid(void);
#ifdef __cplusplus
}
#endif
static inline uint64_t _pthread_threadid_self_np_direct(void) {
#if defined(__arm64__) || defined(__aarch64__)
    uintptr_t slots;
    __asm__ volatile ("mrs %0, tpidrro_el0" : "=r"(slots));
    if (slots & ~(uintptr_t)7) return ((const uint64_t *)(slots & ~(uintptr_t)7))[-1];
#endif
    return __thread_selfid();
}
// The runtime reserves the same thread-specific slots for Swift as Darwin.
#define __PTK_FRAMEWORK_SWIFT_KEY3 103
static inline void *_pthread_getspecific_direct(unsigned long slot) {
    return pthread_getspecific(slot);
}
static inline int _pthread_setspecific_direct(unsigned long slot, void *value) {
    return pthread_setspecific(slot, value);
}
#endif
