#ifndef ALCHEMY_SCHED_H
#define ALCHEMY_SCHED_H
#include "alchemy_c.h"

#define SCHED_OTHER 1
#define SCHED_RR 2
#define SCHED_FIFO 4
#define __SCHED_PARAM_SIZE__ 4

struct sched_param {
    int sched_priority;
    char __opaque[__SCHED_PARAM_SIZE__];
};

#ifdef __cplusplus
extern "C" {
#endif
int sched_get_priority_min(int);
int sched_get_priority_max(int);
#ifdef __cplusplus
}
#endif
#endif
