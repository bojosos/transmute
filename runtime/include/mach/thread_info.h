#ifndef ALCHEMY_MACH_THREAD_INFO_H
#define ALCHEMY_MACH_THREAD_INFO_H
#include "policy.h"
#include "time_value.h"

typedef natural_t thread_flavor_t;
typedef integer_t *thread_info_t;
#define THREAD_INFO_MAX 32
typedef integer_t thread_info_data_t[THREAD_INFO_MAX];

#define THREAD_BASIC_INFO 3
#define THREAD_SCHED_TIMESHARE_INFO 10
#define THREAD_SCHED_RR_INFO 11
#define THREAD_SCHED_FIFO_INFO 12

typedef struct thread_basic_info {
    time_value_t user_time, system_time;
    integer_t cpu_usage;
    policy_t policy;
    integer_t run_state, flags, suspend_count, sleep_time;
} thread_basic_info_data_t, *thread_basic_info_t;
#define THREAD_BASIC_INFO_COUNT ((mach_msg_type_number_t)10)
#define TH_USAGE_SCALE 1000
#define TH_STATE_RUNNING 1
#define TH_STATE_STOPPED 2
#define TH_STATE_WAITING 3
#define TH_STATE_UNINTERRUPTIBLE 4
#define TH_STATE_HALTED 5
#define TH_FLAGS_SWAPPED 1
#define TH_FLAGS_IDLE 2
#define TH_FLAGS_GLOBAL_FORCED_IDLE 4

#endif
