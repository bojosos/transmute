#ifndef ALCHEMY_MACH_VM_PAGE_SIZE_H
#define ALCHEMY_MACH_VM_PAGE_SIZE_H
#include "vm_types.h"
#ifdef __cplusplus
extern "C" {
#endif
extern vm_size_t vm_page_size, vm_page_mask;
extern int vm_page_shift;
extern vm_size_t vm_kernel_page_size, vm_kernel_page_mask;
extern int vm_kernel_page_shift;
#define trunc_page(value) ((value) & ~vm_page_mask)
#define round_page(value) trunc_page((value) + vm_page_mask)
#define mach_vm_trunc_page(value) ((mach_vm_offset_t)(value) & ~(mach_vm_offset_t)vm_page_mask)
#define mach_vm_round_page(value) mach_vm_trunc_page((mach_vm_offset_t)(value) + vm_page_mask)
#define trunc_page_kernel(value) ((value) & ~vm_kernel_page_mask)
#define round_page_kernel(value) trunc_page_kernel((value) + vm_kernel_page_mask)
#ifdef __cplusplus
}
#endif
#endif
