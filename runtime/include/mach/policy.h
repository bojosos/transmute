#ifndef ALCHEMY_MACH_POLICY_H
#define ALCHEMY_MACH_POLICY_H
#include "message.h"

typedef int policy_t;
typedef integer_t *policy_info_t, *policy_base_t, *policy_limit_t;
#define POLICY_NULL 0
#define POLICY_TIMESHARE 1
#define POLICY_RR 2
#define POLICY_FIFO 4
#define POLICYCLASS_FIXEDPRI (POLICY_RR | POLICY_FIFO)

/* Mach counts policy records in 32-bit words. */
typedef struct policy_timeshare_info {
    integer_t max_priority, base_priority, cur_priority;
    boolean_t depressed;
    integer_t depress_priority;
} policy_timeshare_info_data_t, *policy_timeshare_info_t;
#define POLICY_TIMESHARE_INFO_COUNT ((mach_msg_type_number_t)5)

typedef struct policy_rr_info {
    integer_t max_priority, base_priority, quantum;
    boolean_t depressed;
    integer_t depress_priority;
} policy_rr_info_data_t, *policy_rr_info_t;
#define POLICY_RR_INFO_COUNT ((mach_msg_type_number_t)5)

typedef struct policy_fifo_info {
    integer_t max_priority, base_priority;
    boolean_t depressed;
    integer_t depress_priority;
} policy_fifo_info_data_t, *policy_fifo_info_t;
#define POLICY_FIFO_INFO_COUNT ((mach_msg_type_number_t)4)

#endif
