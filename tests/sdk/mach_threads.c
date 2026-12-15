#include <mach/mach.h>
#include <pthread_spis.h>
#include <stdio.h>
#include <unistd.h>

_Static_assert(ARM_THREAD_STATE64_COUNT == 68, "Darwin ARM64 register image");
_Alignas(16) static unsigned char stack[8192];
static _Atomic unsigned ready, release_mach;
static thread_t raw_port;
static pthread_t child;
static int token;

static void *run_pthread(void *argument) {
    pthread_t self = pthread_self();
    thread_t port = mach_thread_self();
    if (!self || port == raw_port || pthread_mach_thread_np(self) != port ||
        pthread_from_mach_thread_np(port) != self) return NULL;
    return argument;
}

static void *bootstrap(void *argument) {
    unsigned char local;
    raw_port = mach_thread_self();
    if ((uintptr_t)&local < (uintptr_t)stack || (uintptr_t)&local >= (uintptr_t)(stack + sizeof(stack)) ||
        argument != &token || pthread_self() || pthread_from_mach_thread_np(raw_port) ||
        pthread_create_from_mach_thread(&child, NULL, run_pthread, argument)) {
        ready = 2;
        return NULL;
    }
    ready = 1;
    while (!release_mach) swtch_pri(0);
    thread_terminate(raw_port);
    ready = 3;  /* self-termination must not return */
    return NULL;
}

static int still_running(thread_t port) {
    thread_act_array_t list;
    mach_msg_type_number_t count;
    if (task_threads(mach_task_self(), &list, &count)) return -1;
    int found = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (list[i] == port) found = 1;
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    if (vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof(*list))) return -1;
    return found;
}

int main(void) {
    arm_thread_state64_t state = {0};
    arm_thread_state64_set_pc_fptr(state, &bootstrap);
    arm_thread_state64_set_sp(state, stack + sizeof(stack));
    state.__x[0] = (uintptr_t)&token;
    struct { thread_t port; unsigned guard; } out = {THREAD_NULL, 0x12345678};
    const task_t task = mach_task_self();
    thread_state_t registers = (thread_state_t)&state;
    const mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    if (thread_create_running(TASK_NULL, ARM_THREAD_STATE64, registers, count, &out.port) != KERN_INVALID_ARGUMENT ||
        thread_create_running(task, ARM_THREAD_STATE64, registers, count - 1, &out.port) != KERN_INVALID_ARGUMENT ||
        thread_create_running(task, ARM_THREAD_STATE64, NULL, count, &out.port) != KERN_INVALID_ADDRESS ||
        thread_create_running(task, ARM_THREAD_STATE64, registers, count, NULL) != KERN_INVALID_ADDRESS) return 1;
    state.__sp--;
    if (thread_create_running(task, ARM_THREAD_STATE64, registers, count, &out.port) != KERN_INVALID_ARGUMENT) return 2;
    arm_thread_state64_set_sp(state, 16);
    if (thread_create_running(task, ARM_THREAD_STATE64, registers, count, &out.port) != KERN_INVALID_ADDRESS) return 2;
    arm_thread_state64_set_sp(state, stack + sizeof(stack));
    state.__pc = (uintptr_t)stack;
    if (thread_create_running(task, ARM_THREAD_STATE64, registers, count, &out.port) != KERN_INVALID_ADDRESS) return 3;
    arm_thread_state64_set_pc_fptr(state, &bootstrap);
    state.__x[1] = 1;
    if (thread_create_running(task, ARM_THREAD_STATE64, registers, count, &out.port) != KERN_NOT_SUPPORTED ||
        out.port != THREAD_NULL || out.guard != 0x12345678) return 4;
    state.__x[1] = 0;
    if (thread_create_running(task, ARM_THREAD_STATE64, registers, count, &out.port) ||
        !MACH_PORT_VALID(out.port) || out.guard != 0x12345678) return 5;
    for (unsigned i = 0; i < 2000 && !ready; ++i) usleep(1000);
    int running = ready == 1 && raw_port == out.port && !pthread_from_mach_thread_np(raw_port) &&
                  still_running(raw_port) == 1 && thread_terminate(raw_port) == KERN_NOT_SUPPORTED;
    release_mach = 1;
    if (!running) return 6;
    void *result;
    if (pthread_join(child, &result) || result != &token) return 7;
    for (unsigned i = 0; i < 2000 && still_running(raw_port) == 1; ++i) usleep(1000);
    if (still_running(raw_port) || ready != 1) return 8;
    puts("SDK Mach threads passed");
    return 0;
}
