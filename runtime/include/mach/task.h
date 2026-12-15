#ifndef ALCHEMY_MACH_TASK_H
#define ALCHEMY_MACH_TASK_H
#include "message.h"
#include "thread_status.h"
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t task_threads(task_t, thread_act_array_t *, mach_msg_type_number_t *);
kern_return_t thread_create_running(task_t, thread_state_flavor_t, thread_state_t,
                                    mach_msg_type_number_t, thread_act_t *);
kern_return_t task_get_special_port(task_t, int, mach_port_t *);
kern_return_t task_set_special_port(task_t, int, mach_port_t);
#ifdef __cplusplus
}
#endif
#endif
