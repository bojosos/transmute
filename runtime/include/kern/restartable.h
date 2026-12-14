#ifndef ALCHEMY_KERN_RESTARTABLE_H
#define ALCHEMY_KERN_RESTARTABLE_H
#include <mach/task.h>
#include <mach/vm_types.h>
typedef struct {
    mach_vm_address_t location;
    unsigned short length;
    unsigned short recovery_offs;
    unsigned int flags;
} task_restartable_range_t;
typedef task_restartable_range_t *task_restartable_range_array_t;
#define TASK_RESTARTABLE_OFFSET_MAX 4096u
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t task_restartable_ranges_register(task_t, task_restartable_range_array_t, mach_msg_type_number_t);
kern_return_t task_restartable_ranges_synchronize(task_t);
#ifdef __cplusplus
}
#endif
#endif
