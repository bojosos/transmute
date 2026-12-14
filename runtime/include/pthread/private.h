#ifndef ALCHEMY_PTHREAD_PRIVATE_H
#define ALCHEMY_PTHREAD_PRIVATE_H
#include <pthread.h>
// The runtime reserves the same thread-specific slots for Swift as Darwin.
#define __PTK_FRAMEWORK_SWIFT_KEY3 103
static inline void *_pthread_getspecific_direct(unsigned long slot) {
    return pthread_getspecific(slot);
}
static inline int _pthread_setspecific_direct(unsigned long slot, void *value) {
    return pthread_setspecific(slot, value);
}
#endif
