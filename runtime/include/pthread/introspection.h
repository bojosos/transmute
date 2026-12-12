#ifndef ALCHEMY_PTHREAD_INTROSPECTION_H
#define ALCHEMY_PTHREAD_INTROSPECTION_H

#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef void (*pthread_introspection_hook_t)(unsigned int, pthread_t, void *, size_t);
enum {
    PTHREAD_INTROSPECTION_THREAD_CREATE = 1,
    PTHREAD_INTROSPECTION_THREAD_START = 2,
    PTHREAD_INTROSPECTION_THREAD_TERMINATE = 3,
    PTHREAD_INTROSPECTION_THREAD_DESTROY = 4
};
pthread_introspection_hook_t pthread_introspection_hook_install(pthread_introspection_hook_t);
int pthread_introspection_setspecific_np(pthread_t, pthread_key_t, const void *);
void *pthread_introspection_getspecific_np(pthread_t, pthread_key_t);
#ifdef __cplusplus
}
#endif
#endif
