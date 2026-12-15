#ifndef ALCHEMY_MACH_THREAD_ACT_H
#define ALCHEMY_MACH_THREAD_ACT_H
#include "mach_types.h"
#include "thread_info.h"
#include "thread_policy.h"
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t thread_resume(thread_act_t);
kern_return_t thread_terminate(thread_act_t);
kern_return_t thread_info(thread_inspect_t, thread_flavor_t, thread_info_t, mach_msg_type_number_t *);
kern_return_t thread_policy_get(thread_inspect_t, thread_policy_flavor_t, thread_policy_t,
                                mach_msg_type_number_t *, boolean_t *);
kern_return_t thread_policy_set(thread_act_t, thread_policy_flavor_t, thread_policy_t, mach_msg_type_number_t);
#ifdef __cplusplus
}
#endif
#endif
