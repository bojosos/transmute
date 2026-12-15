#ifndef ALCHEMY_MACH_ARM_THREAD_STATUS_H
#define ALCHEMY_MACH_ARM_THREAD_STATUS_H
#include <mach/arm/_structs.h>
#include <mach/message.h>

typedef struct __darwin_arm_thread_state64 arm_thread_state64_t;
#define ARM_THREAD_STATE64 6
#define ARM_THREAD_STATE64_COUNT ((mach_msg_type_number_t)(sizeof(arm_thread_state64_t) / sizeof(natural_t)))
#define arm_thread_state64_get_pc(s) ((uintptr_t)(s).__pc)
#define arm_thread_state64_get_pc_fptr(s) ((void *)arm_thread_state64_get_pc(s))
#define arm_thread_state64_set_pc_fptr(s, f) ((s).__pc = (uintptr_t)(f))
#define arm_thread_state64_get_lr(s) ((uintptr_t)(s).__lr)
#define arm_thread_state64_get_lr_fptr(s) ((void *)arm_thread_state64_get_lr(s))
#define arm_thread_state64_set_lr_fptr(s, f) ((s).__lr = (uintptr_t)(f))
#define arm_thread_state64_get_sp(s) ((uintptr_t)(s).__sp)
#define arm_thread_state64_set_sp(s, p) ((s).__sp = (uintptr_t)(p))
#define arm_thread_state64_get_fp(s) ((uintptr_t)(s).__fp)
#define arm_thread_state64_set_fp(s, p) ((s).__fp = (uintptr_t)(p))
#endif
