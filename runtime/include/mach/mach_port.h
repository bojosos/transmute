#ifndef ALCHEMY_MACH_PORT_H
#define ALCHEMY_MACH_PORT_H
#include "message.h"
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t mach_port_allocate(ipc_space_t, mach_port_right_t, mach_port_name_t *);
kern_return_t mach_port_allocate_name(ipc_space_t, mach_port_right_t, mach_port_name_t);
kern_return_t mach_port_destroy(ipc_space_t, mach_port_name_t);
kern_return_t mach_port_deallocate(ipc_space_t, mach_port_name_t);
kern_return_t mach_port_type(ipc_space_t, mach_port_name_t, mach_port_type_t *);
kern_return_t mach_port_insert_right(ipc_space_t, mach_port_name_t, mach_port_t, mach_msg_type_name_t);
kern_return_t mach_port_get_refs(ipc_space_t, mach_port_name_t, mach_port_right_t, mach_port_urefs_t *);
kern_return_t mach_port_mod_refs(ipc_space_t, mach_port_name_t, mach_port_right_t, mach_port_delta_t);
kern_return_t mach_port_move_member(ipc_space_t, mach_port_name_t, mach_port_name_t);
kern_return_t mach_port_insert_member(ipc_space_t, mach_port_name_t, mach_port_name_t);
kern_return_t mach_port_extract_member(ipc_space_t, mach_port_name_t, mach_port_name_t);
kern_return_t mach_port_get_context(ipc_space_t, mach_port_name_t, mach_port_context_t *);
kern_return_t mach_port_set_context(ipc_space_t, mach_port_name_t, mach_port_context_t);
#ifdef __cplusplus
}
#endif
#endif
