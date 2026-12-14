#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <kern/restartable.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>

_Static_assert(sizeof(mach_timebase_info_data_t) == 8, "Mach timebase ABI");
_Static_assert(sizeof(mach_msg_header_t) == 24 && sizeof(mach_port_t) == 4, "Mach IPC ABI");
_Static_assert(sizeof(vm_address_t) == 8 && sizeof(mach_vm_size_t) == 8, "Darwin LP64");
_Static_assert(sizeof(task_restartable_range_t) == 16, "Mach restartable range ABI");
_Static_assert(sizeof(time_value_t) == 8 && sizeof(thread_basic_info_data_t) == 40 &&
               offsetof(struct thread_basic_info, policy) == 20 && THREAD_BASIC_INFO_COUNT == 10, "basic thread info ABI");
_Static_assert(sizeof(struct policy_timeshare_info) == 20 && offsetof(struct policy_timeshare_info, depressed) == 12 &&
               POLICY_TIMESHARE_INFO_COUNT == 5 && sizeof(policy_rr_info_data_t) == 20 &&
               sizeof(policy_fifo_info_data_t) == 16, "Mach scheduling ABI");
_Static_assert(THREAD_STANDARD_POLICY == THREAD_EXTENDED_POLICY && THREAD_STANDARD_POLICY_COUNT == 0 &&
               THREAD_EXTENDED_POLICY_COUNT == 1, "Mach policy flavors");

static int inspect_thread(thread_act_t thread) {
    if (pthread_mach_thread_np(pthread_self()) != thread) return 24;
    struct thread_basic_info basic;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&basic, &count) ||
        count != THREAD_BASIC_INFO_COUNT || basic.policy != POLICY_TIMESHARE ||
        basic.run_state != TH_STATE_RUNNING) return 25;
    policy_timeshare_info_data_t info;
    count = POLICY_TIMESHARE_INFO_COUNT;
    if (thread_info(thread, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t)&info, &count) ||
        count != POLICY_TIMESHARE_INFO_COUNT || info.max_priority != 63 ||
        info.base_priority != info.cur_priority || info.base_priority <= 0 ||
        info.base_priority > info.max_priority || info.depressed || info.depress_priority != -1) return 26;
    thread_info_data_t words;
    count = THREAD_INFO_MAX;
    if (thread_info(thread, THREAD_SCHED_RR_INFO, words, &count) != KERN_INVALID_POLICY ||
        thread_info(thread, THREAD_SCHED_FIFO_INFO, words, &count) != KERN_INVALID_POLICY) return 27;
    thread_extended_policy_data_t policy = {FALSE};
    boolean_t defaults = FALSE;
    count = THREAD_EXTENDED_POLICY_COUNT;
    if (thread_policy_set(thread, THREAD_STANDARD_POLICY, NULL, THREAD_STANDARD_POLICY_COUNT) ||
        thread_policy_get(thread, THREAD_EXTENDED_POLICY, (thread_policy_t)&policy, &count, &defaults) ||
        count != THREAD_EXTENDED_POLICY_COUNT || !policy.timeshare) return 28;
    return 0;
}

static int inspect_task(task_t self) {
    thread_act_array_t threads = 0;
    mach_msg_type_number_t count = 0;
    if (task_threads(self, &threads, &count) || !threads || !count) return 20;
    thread_act_t caller = mach_thread_self();
    int status = inspect_thread(caller);
    if (status) return status;
    int found = 0;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        found |= threads[i] == caller;
        if (mach_port_deallocate(self, threads[i])) return 21;
    }
    if (!found || mach_port_deallocate(self, caller) ||
        vm_deallocate(self, (vm_address_t)threads, count * sizeof(*threads))) return 22;
    task_restartable_range_t range = {(mach_vm_address_t)&inspect_task, 4, 4, 0};
    if (task_restartable_ranges_synchronize(TASK_NULL) != MACH_SEND_INVALID_DEST ||
        task_restartable_ranges_register(self, &range, 0) != KERN_INVALID_ARGUMENT ||
        task_restartable_ranges_register(self, &range, 1) != KERN_NOT_SUPPORTED ||
        task_restartable_ranges_synchronize(self) != KERN_SUCCESS) return 23;
    return 0;
}

int main(void) {
    mach_timebase_info_data_t scale;
    uint64_t before = mach_absolute_time(), continuous = mach_continuous_time();
    if (mach_timebase_info(&scale) || !scale.numer || !scale.denom ||
        mach_absolute_time() < before || mach_continuous_time() < continuous) return 1;
    task_t self = mach_task_self();
    int status = inspect_task(self);
    if (status) return status;
    vm_size_t page;
    if (!mach_task_is_self(self) || host_page_size(mach_host_self(), &page) ||
        page != vm_page_size || page != (1UL << vm_page_shift) || vm_page_mask != page - 1 ||
        round_page(page + 1) != 2 * page || trunc_page(page + 1) != page ||
        mach_vm_round_page(0x100000001ULL) != 0x100000000ULL + page ||
        mach_vm_trunc_page(0x100000001ULL) != 0x100000000ULL) return 2;

    mach_port_t port;
    if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &port) || !MACH_PORT_VALID(port) ||
        mach_port_insert_right(self, port, port, MACH_MSG_TYPE_MAKE_SEND)) return 3;
    mach_port_type_t type;
    mach_port_urefs_t refs;
    if (mach_port_type(self, port, &type) || !(type & MACH_PORT_TYPE_SEND) ||
        !(type & MACH_PORT_TYPE_RECEIVE) || mach_port_get_refs(self, port, MACH_PORT_RIGHT_SEND, &refs) ||
        refs != 1) return 4;
    struct Packet { mach_msg_header_t header; uint64_t value; };
    struct Packet sent = {{MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), sizeof sent, port,
                           MACH_PORT_NULL, MACH_PORT_NULL, 17}, 0x1234567887654321ULL};
    struct { struct Packet packet; mach_msg_trailer_t trailer; } received = {0};
    if (mach_msg(&sent.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof sent, 0, 0, 100, 0) ||
        mach_msg(&received.packet.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof received, port, 100, 0) ||
        received.packet.header.msgh_id != 17 || received.packet.value != sent.value) return 5;
    if (mach_msg(&received.packet.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof received, port, 0, 0)
        != MACH_RCV_TIMED_OUT || mach_port_destroy(self, port)) return 6;

    mach_vm_address_t base = 0;
    if (mach_vm_allocate(self, &base, page * 2, VM_FLAGS_ANYWHERE) || !base || (base & vm_page_mask)) return 7;
    *(volatile uint64_t *)base = sent.value;
    if (mach_vm_protect(self, base, page, FALSE, VM_PROT_READ) ||
        mach_vm_copy(self, base, page, base + page) || *(volatile uint64_t *)(base + page) != sent.value) return 8;
    vm_offset_t copy;
    mach_msg_type_number_t bytes;
    if (mach_vm_read(self, base, page, &copy, &bytes) || !copy || bytes != page ||
        *(volatile uint64_t *)copy != sent.value) return 9;
    if (vm_deallocate(self, copy, bytes) || mach_vm_deallocate(self, base, page * 2)) return 10;
    puts("SDK Mach passed");
    return 0;
}
