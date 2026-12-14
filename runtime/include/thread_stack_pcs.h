#ifndef ALCHEMY_THREAD_STACK_PCS_H
#define ALCHEMY_THREAD_STACK_PCS_H
#include <mach/vm_types.h>
#ifdef __cplusplus
extern "C" {
#endif
int thread_stack_pcs(vm_address_t *, unsigned, unsigned *);
int thread_stack_async_pcs(vm_address_t *, unsigned, unsigned *);
#ifdef __cplusplus
}
#endif
#endif
