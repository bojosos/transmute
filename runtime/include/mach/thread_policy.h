#ifndef ALCHEMY_MACH_THREAD_POLICY_H
#define ALCHEMY_MACH_THREAD_POLICY_H
#include "message.h"

typedef natural_t thread_policy_flavor_t;
typedef integer_t *thread_policy_t;

/* A zero-word standard request and a one-word extended request share a flavor. */
#define THREAD_STANDARD_POLICY 1
#define THREAD_STANDARD_POLICY_COUNT 0
typedef struct thread_standard_policy {
    natural_t no_data;
} thread_standard_policy_data_t, *thread_standard_policy_t;

#define THREAD_EXTENDED_POLICY 1
#define THREAD_EXTENDED_POLICY_COUNT ((mach_msg_type_number_t)1)
typedef struct thread_extended_policy {
    boolean_t timeshare;
} thread_extended_policy_data_t, *thread_extended_policy_t;

#define THREAD_TIME_CONSTRAINT_POLICY 2
#define THREAD_TIME_CONSTRAINT_POLICY_COUNT ((mach_msg_type_number_t)4)
typedef struct thread_time_constraint_policy {
    uint32_t period, computation, constraint;
    boolean_t preemptible;
} thread_time_constraint_policy_data_t, *thread_time_constraint_policy_t;

#define THREAD_PRECEDENCE_POLICY 3
#define THREAD_PRECEDENCE_POLICY_COUNT ((mach_msg_type_number_t)1)
typedef struct thread_precedence_policy {
    integer_t importance;
} thread_precedence_policy_data_t, *thread_precedence_policy_t;

#define THREAD_AFFINITY_POLICY 4
#define THREAD_AFFINITY_POLICY_COUNT ((mach_msg_type_number_t)1)
#define THREAD_AFFINITY_TAG_NULL 0
typedef struct thread_affinity_policy {
    integer_t affinity_tag;
} thread_affinity_policy_data_t, *thread_affinity_policy_t;

#define THREAD_BACKGROUND_POLICY 5
#define THREAD_BACKGROUND_POLICY_COUNT ((mach_msg_type_number_t)1)
#define THREAD_BACKGROUND_POLICY_DARWIN_BG 0x1000
typedef struct thread_background_policy {
    integer_t priority;
} thread_background_policy_data_t, *thread_background_policy_t;

#define THREAD_LATENCY_QOS_POLICY 7
#define THREAD_LATENCY_QOS_POLICY_COUNT ((mach_msg_type_number_t)1)
typedef integer_t thread_latency_qos_t;
typedef struct thread_latency_qos_policy {
    thread_latency_qos_t thread_latency_qos_tier;
} thread_latency_qos_policy_data_t, *thread_latency_qos_policy_t;

#define THREAD_THROUGHPUT_QOS_POLICY 8
#define THREAD_THROUGHPUT_QOS_POLICY_COUNT ((mach_msg_type_number_t)1)
typedef integer_t thread_throughput_qos_t;
typedef struct thread_throughput_qos_policy {
    thread_throughput_qos_t thread_throughput_qos_tier;
} thread_throughput_qos_policy_data_t, *thread_throughput_qos_policy_t;

#endif
