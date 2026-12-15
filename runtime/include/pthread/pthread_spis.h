#ifndef ALCHEMY_PTHREAD_SPIS_H
#define ALCHEMY_PTHREAD_SPIS_H
#include <pthread.h>
#ifdef __cplusplus
extern "C" {
#endif
int pthread_create_from_mach_thread(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
#ifdef __cplusplus
}
#endif
#endif
