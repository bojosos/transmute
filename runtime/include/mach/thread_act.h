#ifndef ALCHEMY_MACH_THREAD_ACT_H
#define ALCHEMY_MACH_THREAD_ACT_H
#include "mach_types.h"
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t thread_resume(thread_act_t);
#ifdef __cplusplus
}
#endif
#endif
