#ifndef ALCHEMY_MACH_TYPES_H
#define ALCHEMY_MACH_TYPES_H
#include "boolean.h"
#include "kern_return.h"
#include "port.h"
typedef mach_port_t task_t;
typedef mach_port_t task_name_t;
typedef mach_port_t thread_t;
typedef mach_port_t thread_act_t;
typedef mach_port_t thread_inspect_t;
typedef mach_port_t thread_read_t;
typedef thread_act_t *thread_act_array_t;
typedef mach_port_t host_t;
typedef mach_port_t ipc_space_t;
typedef mach_port_t vm_map_t;
typedef mach_port_t vm_map_read_t;
typedef mach_port_t vm_task_entry_t;
#define TASK_NULL MACH_PORT_NULL
#define THREAD_NULL MACH_PORT_NULL
#define THREAD_INSPECT_NULL MACH_PORT_NULL
#define THREAD_READ_NULL MACH_PORT_NULL
#define HOST_NULL MACH_PORT_NULL
#endif
