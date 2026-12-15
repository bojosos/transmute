#ifndef ALCHEMY_DISPATCH_PRIVATE_H
#define ALCHEMY_DISPATCH_PRIVATE_H

#include <dispatch/dispatch.h>

#define DISPATCH_QUEUE_OVERCOMMIT 0x2ull
#define DISPATCH_QUEUE_WIDTH_ACTIVE_CPUS (-1)
#define DISPATCH_QUEUE_WIDTH_MAX_PHYSICAL_CPUS (-2)
#define DISPATCH_QUEUE_WIDTH_MAX_LOGICAL_CPUS (-3)

#ifdef __cplusplus
extern "C" {
#endif
void dispatch_queue_set_width(dispatch_queue_t queue, long width);
#ifdef __cplusplus
}
#endif
#endif
