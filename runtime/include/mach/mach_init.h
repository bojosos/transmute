#ifndef ALCHEMY_MACH_INIT_H
#define ALCHEMY_MACH_INIT_H
#include "mach_types.h"
#ifdef __cplusplus
extern "C" {
#endif
extern mach_port_t mach_task_self_;
#define mach_task_self() (mach_task_self_)
mach_port_t mach_host_self(void);
mach_port_t mach_thread_self(void);
boolean_t swtch(void);
boolean_t swtch_pri(int);
mach_port_t mach_reply_port(void);
boolean_t mach_task_is_self(task_name_t);
kern_return_t host_page_size(host_t, vm_size_t *);
#ifdef __cplusplus
}
#endif
#endif
