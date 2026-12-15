#ifndef ALCHEMY_MACH_VM_MAP_H
#define ALCHEMY_MACH_VM_MAP_H
#include "message.h"
#include "vm_inherit.h"
#include "vm_page_size.h"
#include "vm_prot.h"
#include "vm_statistics.h"
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t vm_allocate(vm_map_t, vm_address_t *, vm_size_t, int);
kern_return_t vm_deallocate(vm_map_t, vm_address_t, vm_size_t);
kern_return_t vm_protect(vm_map_t, vm_address_t, vm_size_t, boolean_t, vm_prot_t);
kern_return_t vm_inherit(vm_map_t, vm_address_t, vm_size_t, vm_inherit_t);
kern_return_t vm_copy(vm_map_t, vm_address_t, vm_size_t, vm_address_t);
kern_return_t vm_remap(vm_map_t, vm_address_t *, vm_size_t, vm_address_t, int, vm_map_t, vm_address_t,
                       boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);
kern_return_t vm_read(vm_map_read_t, vm_address_t, vm_size_t, vm_offset_t *, mach_msg_type_number_t *);
kern_return_t vm_read_overwrite(vm_map_read_t, vm_address_t, vm_size_t, vm_address_t, vm_size_t *);
kern_return_t vm_write(vm_map_t, vm_address_t, vm_offset_t, mach_msg_type_number_t);
#ifdef __cplusplus
}
#endif
#endif
