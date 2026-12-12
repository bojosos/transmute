#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>

static const char key;

static void increment(void *context) {
    ++*(int *)context;
}

static void signal_done(void *context) {
    dispatch_semaphore_signal(context);
}

static dispatch_time_t deadline(void) {
    return dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
}

int main(void) {
    int count = 0;
    int *result = &count;
    dispatch_queue_t queue = dispatch_queue_create("sdk.serial", DISPATCH_QUEUE_SERIAL_INACTIVE);
    dispatch_queue_set_specific(queue, &key, result, NULL);
    if (dispatch_queue_get_specific(queue, &key) != result || dispatch_get_specific(&key)) return 1;
    dispatch_group_t group = dispatch_group_create();
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_group_async_f(group, queue, result, increment);
    dispatch_group_async(group, queue, ^{
        dispatch_assert_queue(queue);
        if (dispatch_get_specific(&key) == result &&
            !strcmp(dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL), "sdk.serial")) *result += 4;
    });
    dispatch_group_notify_f(group, queue, done, signal_done);
    if (!dispatch_group_wait(group, DISPATCH_TIME_NOW)) return 2;
    dispatch_activate(queue);
    if (dispatch_semaphore_wait(done, deadline()) || dispatch_group_wait(group, DISPATCH_TIME_NOW) || count != 5) return 3;
    dispatch_release(group);

    // Both merges occur before activation, so the handler must see their sum.
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_ADD, 0, 0, queue);
    if (!source) return 4;
    dispatch_set_context(source, done);
    dispatch_source_set_event_handler(source, ^{
        *result += (int)dispatch_source_get_data(source);
        dispatch_source_cancel(source);
    });
    dispatch_source_set_cancel_handler_f(source, signal_done);
    dispatch_source_merge_data(source, 2);
    dispatch_source_merge_data(source, 3);
    dispatch_activate(source);
    if (dispatch_semaphore_wait(done, deadline()) || count != 10 || !dispatch_source_testcancel(source)) return 5;
    dispatch_barrier_sync_f(queue, result, increment);
    dispatch_release(source);
    dispatch_release(queue);

    // The upstream concur and readsync binaries request the overcommit flag.
    dispatch_queue_t workers = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 2);
    if (!workers || workers == dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0) ||
        dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 6)) return 6;
    dispatch_async(workers, ^{ dispatch_semaphore_signal(done); });
    if (dispatch_semaphore_wait(done, deadline())) return 7;
    dispatch_release(done);

    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_UTILITY, -4);
    if (!attr || dispatch_queue_attr_make_with_qos_class(attr, QOS_CLASS_UTILITY, 1)) return 8;
    dispatch_queue_t concurrent = dispatch_queue_create("sdk.concurrent", attr);
    int priority = 0;
    if (dispatch_queue_get_qos_class(concurrent, &priority) != QOS_CLASS_UTILITY || priority != -4) return 9;
    dispatch_async_f(concurrent, result, increment);
    dispatch_barrier_sync(concurrent, ^{ *result *= 2; });
    if (count != 24) return 10;
    dispatch_release(concurrent);
    puts("SDK dispatch passed");
    return 0;
}
