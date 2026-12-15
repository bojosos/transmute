#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char key;

static void increment(void *context) {
    ++*(int *)context;
}

static void signal_done(void *context) {
    dispatch_semaphore_signal(context);
}

static void record_index(void *context, size_t index) {
    if (dispatch_get_specific(&key) == context) ((int *)context)[index] = (int)index + 1;
}

struct cleanup {
    dispatch_queue_t expected;
    dispatch_semaphore_t done;
};

static void check_cleanup(void *context) {
    const struct cleanup *value = context;
    dispatch_assert_queue(value->expected);
    dispatch_semaphore_signal(value->done);
}

static dispatch_time_t deadline(void) {
    return dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
}

static int check_source_lifetime(dispatch_queue_t queue, dispatch_semaphore_t done) {
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_REPLACE, 0, 0, queue);
    if (!source) return 19;
    struct cleanup finalizer = {queue, done};
    int canceled = 0;
    int *flag = &canceled;
    dispatch_set_context(source, &finalizer);
    dispatch_set_finalizer_f(source, check_cleanup);
    dispatch_source_set_cancel_handler(source, ^{ *flag = 1; });
    dispatch_source_set_event_handler(source, ^{ dispatch_semaphore_signal(done); });
    dispatch_activate(source);

    // Replacing an undelivered value with zero withdraws that event.
    dispatch_suspend(queue);
    dispatch_source_merge_data(source, 7);
    dispatch_source_merge_data(source, 0);
    dispatch_resume(queue);
    dispatch_sync(queue, ^{});
    if (!dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) return 20;

    // A handler installed after registration is still called.
    dispatch_source_set_registration_handler(source, ^{ dispatch_semaphore_signal(done); });
    if (dispatch_semaphore_wait(done, deadline())) return 21;

    // The target cannot deliver cancellation or the finalizer while suspended.
    dispatch_suspend(queue);
    dispatch_source_cancel(source);
    dispatch_release(source);
    if (!dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) return 22;
    dispatch_resume(queue);
    if (dispatch_semaphore_wait(done, deadline()) || !canceled) return 23;

    // Suspending from the registration callback must defer data that was
    // already pending at activation. The serial fence observes that callback.
    dispatch_source_t held = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, queue);
    dispatch_source_set_registration_handler(held, ^{ dispatch_suspend(held); });
    dispatch_source_set_event_handler(held, ^{ dispatch_semaphore_signal(done); });
    dispatch_source_merge_data(held, 1);
    dispatch_activate(held);
    dispatch_sync(queue, ^{});
    if (!dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) return 31;
    dispatch_resume(held);
    if (dispatch_semaphore_wait(done, deadline())) return 32;
    dispatch_source_cancel(held);
    dispatch_release(held);
    return 0;
}

static int check_channel(dispatch_queue_t queue, dispatch_semaphore_t done) {
    // Keep an embedded NUL across a region boundary and a short channel read.
    dispatch_data_t first = dispatch_data_create("xA", 2, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    dispatch_data_t second = dispatch_data_create("\0By", 3, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    dispatch_data_t joined = dispatch_data_create_concat(first, second);
    dispatch_data_t payload = dispatch_data_create_subrange(joined, 1, 3);
    dispatch_release(first);
    dispatch_release(second);
    dispatch_release(joined);
    if (dispatch_data_get_size(payload) != 3 || dispatch_data_get_size(dispatch_data_empty)) return 24;
    if (!dispatch_data_apply(payload, ^bool(dispatch_data_t region, size_t offset, const void *bytes, size_t size) {
        return region && offset <= 3 && size <= 3 - offset && !memcmp(bytes, &"A\0B"[offset], size);
    })) return 25;

    int fds[2];
    if (pipe(fds)) return 26;
    struct state { int failed, cleaned; size_t length; char bytes[3]; } state = {0}, *s = &state;
    dispatch_write(fds[1], payload, queue, ^(dispatch_data_t remainder, int error) {
        dispatch_assert_queue(queue);
        if (error || remainder) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    dispatch_release(payload);
    if (dispatch_semaphore_wait(done, deadline()) || s->failed || close(fds[1])) return 27;

    dispatch_io_t channel = dispatch_io_create(DISPATCH_IO_STREAM, fds[0], queue, ^(int error) {
        s->cleaned = !error;
        dispatch_semaphore_signal(done);
    });
    if (!channel || dispatch_io_get_descriptor(channel) != fds[0]) return 28;
    dispatch_io_set_high_water(channel, 2);
    dispatch_io_read(channel, 0, 3, queue, ^(bool finished, dispatch_data_t chunk, int error) {
        dispatch_assert_queue(queue);
        if (error) s->failed = 1;
        if (chunk && dispatch_data_get_size(chunk)) {
            const void *bytes = NULL;
            size_t length = 0;
            dispatch_data_t map = dispatch_data_create_map(chunk, &bytes, &length);
            if (length > 2 || length > sizeof(s->bytes) - s->length) s->failed = 1;
            else {
                memcpy(s->bytes + s->length, bytes, length);
                s->length += length;
            }
            dispatch_release(map);
        }
        if (finished) dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, deadline()) || s->failed || s->length != 3 || memcmp(s->bytes, "A\0B", 3))
        return 29;
    dispatch_io_close(channel, 0);
    dispatch_release(channel);
    if (dispatch_semaphore_wait(done, deadline()) || !s->cleaned || close(fds[0])) return 30;
    return 0;
}

static int ordered_writes(dispatch_queue_t queue, dispatch_semaphore_t done) {
    char name[] = "/tmp/alchemy-dispatch-XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || unlink(name) || fcntl(fd, F_NOCACHE, 1)) return 35;
    // The first completion cannot run until explicitly activated. Later
    // writes to this fd must still progress in submission order.
    dispatch_queue_t held = dispatch_queue_create("sdk.held", DISPATCH_QUEUE_SERIAL_INACTIVE);
    enum { count = 32 };
    struct state { int next, failed; } state = {1, 0}, *s = &state;
    for (int i = 0; i < count; ++i) {
        dispatch_data_t part = dispatch_data_create(&i, sizeof i, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        dispatch_queue_t target = i ? queue : held;
        dispatch_write(fd, part, target, ^(dispatch_data_t remainder, int error) {
            dispatch_assert_queue(target);
            if (error || remainder || (i && i != s->next++)) s->failed = 1;
            if (i == count - 1 || !i) dispatch_semaphore_signal(done);
        });
        dispatch_release(part);
    }
    if (dispatch_semaphore_wait(done, deadline()) || s->failed || s->next != count) return 36;
    int bytes[count];
    if (pread(fd, bytes, sizeof bytes, 0) != (ssize_t)sizeof bytes) return 37;
    for (int i = 0; i < count; ++i) if (bytes[i] != i) return 38;
    dispatch_activate(held);
    if (dispatch_semaphore_wait(done, deadline()) || s->failed) return 39;
    dispatch_release(held);
    return close(fd) ? 40 : 0;
}

static int check_duplex(dispatch_queue_t queue, dispatch_semaphore_t done) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 47;
    // The peer cannot reply until it sees the request. The pending read
    // must let the write proceed and both callbacks must remain ordered.
    int step = 0, *progress = &step;
    dispatch_read(pair[0], SIZE_MAX, queue, ^(dispatch_data_t data, int error) {
        if (!error && data && dispatch_data_get_size(data) == 1) {
            const void *bytes;
            dispatch_data_t map = dispatch_data_create_map(data, &bytes, NULL);
            if (*(const char *)bytes == 'R') *progress = 1;
            dispatch_release(map);
        }
        dispatch_semaphore_signal(done);
    });
    dispatch_data_t request = dispatch_data_create("Q", 1, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    dispatch_write(pair[0], request, queue, ^(dispatch_data_t remainder, int error) {
        *progress = *progress == 1 && !error && !remainder ? 2 : -1;
        dispatch_semaphore_signal(done);
    });
    dispatch_release(request);
    struct pollfd ready = {pair[1], POLLIN, 0};
    char byte;
    if (poll(&ready, 1, 5000) != 1 || !(ready.revents & POLLIN) ||
        read(pair[1], &byte, 1) != 1 || byte != 'Q' || write(pair[1], "R", 1) != 1) return 48;
    if (dispatch_semaphore_wait(done, deadline()) || dispatch_semaphore_wait(done, deadline()) ||
        step != 2 || close(pair[0]) || close(pair[1])) return 49;
    return 0;
}

static int check_convenience_io(dispatch_queue_t queue, dispatch_semaphore_t done) {
    int fds[2];
    if (pipe(fds)) return 41;
    int input = fds[0], output = fds[1];
    dispatch_semaphore_t received = dispatch_semaphore_create(0);
    int valid = 0, *ok = &valid;
    for (int pass = 0; pass < 2; ++pass) {
        int flags = pass ? 0 : O_NONBLOCK;
        if (fcntl(input, F_SETFL, flags)) return 42;
        valid = 0;
        dispatch_read(input, SIZE_MAX, queue, ^(dispatch_data_t data, int error) {
            dispatch_assert_queue(queue);
            if (!error && data && dispatch_data_get_size(data) == 3) {
                const void *bytes;
                dispatch_data_t map = dispatch_data_create_map(data, &bytes, NULL);
                *ok = !memcmp(bytes, "a\0b", 3);
                dispatch_release(map);
            }
            dispatch_semaphore_signal(received);
        });
        if (!pass) {
            // An empty nonblocking pipe must neither report EAGAIN nor
            // prevent a different descriptor from completing its work.
            int result = ordered_writes(queue, done);
            if (result) return result;
            if (!dispatch_semaphore_wait(received, DISPATCH_TIME_NOW)) return 43;
        }
        // Keep the writer open. Both modes must deliver available bytes
        // without waiting to fill the whole request or see EOF.
        if (write(output, "a\0b", 3) != 3 || dispatch_semaphore_wait(received, deadline()) ||
            !valid || fcntl(input, F_GETFL) != flags) return 44;
    }
    valid = 0;
    dispatch_read(output, 1, queue, ^(dispatch_data_t data, int error) {
        *ok = error == EBADF && data && !dispatch_data_get_size(data);
        dispatch_semaphore_signal(received);
    });
    if (dispatch_semaphore_wait(received, deadline()) || !valid || close(output)) return 45;
    valid = 0;
    dispatch_read(input, 1, queue, ^(dispatch_data_t data, int error) {
        *ok = !error && data && !dispatch_data_get_size(data);
        dispatch_semaphore_signal(received);
    });
    if (dispatch_semaphore_wait(received, deadline()) || !valid || close(input)) return 46;
    dispatch_release(received);
    return check_duplex(queue, done);
}

static int check_vnode(dispatch_queue_t queue, dispatch_semaphore_t done) {
    char first[] = "/tmp/alchemy-vnode-XXXXXX", second[] = "/tmp/alchemy-moved-XXXXXX";
    int a = mkstemp(first), b = mkstemp(second);
    if (a < 0 || b < 0 || close(a) || close(b)) return 50;
    int fd = open(first, O_EVTONLY);
    if (fd < 0 || rename(first, second)) return 51;
    // Register after the rename, when the old path already names another
    // file. Unlinking that replacement must not retire the actual watch.
    int replacement = open(first, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (replacement < 0 || close(replacement)) return 52;
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, fd, DISPATCH_VNODE_RENAME, queue);
    if (!source) return 53;
    dispatch_semaphore_t changed = dispatch_semaphore_create(0);
    int events = 0, *seen = &events;
    dispatch_source_set_registration_handler(source, ^{ dispatch_semaphore_signal(done); });
    dispatch_source_set_event_handler(source, ^{
        if (dispatch_source_get_data(source) == DISPATCH_VNODE_RENAME) ++*seen;
        dispatch_semaphore_signal(changed);
    });
    dispatch_source_set_cancel_handler(source, ^{
        if (close(fd)) *seen = -1;
        dispatch_semaphore_signal(done);
    });
    dispatch_activate(source);
    if (dispatch_semaphore_wait(done, deadline()) || unlink(first)) return 54;
    for (int i = 0; i < 4; ++i) {
        if (rename(i % 2 ? first : second, i % 2 ? second : first) ||
            dispatch_semaphore_wait(changed, deadline())) return 55;
    }
    dispatch_source_cancel(source);
    if (dispatch_semaphore_wait(done, deadline()) || events != 4 ||
        !dispatch_semaphore_wait(changed, DISPATCH_TIME_NOW) || unlink(second)) return 56;
    dispatch_release(source);
    dispatch_release(changed);
    return 0;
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

    // The outstanding enter keeps the group alive through the balanced leave.
    // Hold the queue so that the last external release always happens first.
    dispatch_group_t pending = dispatch_group_create();
    dispatch_suspend(queue);
    dispatch_group_enter(pending);
    dispatch_group_notify_f(pending, queue, done, signal_done);
    dispatch_async(queue, ^{ dispatch_group_leave(pending); });
    dispatch_release(pending);
    dispatch_resume(queue);
    if (dispatch_semaphore_wait(done, deadline())) return 11;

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
    int error = check_source_lifetime(queue, done);
    if (error) return error;
    error = check_channel(queue, done);
    if (error) return error;
    error = check_convenience_io(queue, done);
    if (error) return error;
    error = check_vnode(queue, done);
    if (error) return error;
    dispatch_release(queue);

    // The upstream concur and readsync binaries request the overcommit flag.
    dispatch_queue_t workers = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 2);
    if (!workers || workers == dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0) ||
        dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 6)) return 6;
    dispatch_async(workers, ^{ dispatch_semaphore_signal(done); });
    if (dispatch_semaphore_wait(done, deadline())) return 7;
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_UTILITY, -4);
    if (!attr || dispatch_queue_attr_make_with_qos_class(attr, QOS_CLASS_UTILITY, 1)) return 8;
    dispatch_queue_t concurrent = dispatch_queue_create("sdk.concurrent", attr);
    int priority = 0;
    if (dispatch_queue_get_qos_class(concurrent, &priority) != QOS_CLASS_UTILITY || priority != -4) return 9;
    dispatch_async_f(concurrent, result, increment);
    dispatch_barrier_sync(concurrent, ^{ *result *= 2; });
    if (count != 24) return 10;

    // apply must enter the specified queue, including on helper threads.
    int indexes[4] = {0};
    dispatch_queue_set_specific(concurrent, &key, indexes, NULL);
    dispatch_apply_f(4, concurrent, indexes, record_index);
    for (int i = 0; i < 4; ++i) if (indexes[i] != i + 1) return 12;
    dispatch_release(concurrent);

    dispatch_queue_t serial = dispatch_queue_create("sdk.apply", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(serial, &key, result, NULL);
    dispatch_apply(3, serial, ^(size_t i) {
        dispatch_assert_queue(serial);
        if (dispatch_get_specific(&key) == result && *result == 24 + (int)i) ++*result;
    });
    if (count != 27 || dispatch_get_specific(&key)) return 13;

    // A concurrent child of a serial target inherits its exclusion and keys.
    dispatch_queue_t child = dispatch_queue_create_with_target(
        "sdk.child", DISPATCH_QUEUE_CONCURRENT_INACTIVE, DISPATCH_TARGET_QUEUE_DEFAULT);
    dispatch_set_target_queue(child, serial);
    dispatch_activate(child);
    dispatch_release(serial);
    dispatch_apply(3, child, ^(size_t i) {
        dispatch_assert_queue(child);
        dispatch_assert_queue(serial);
        if (dispatch_get_specific(&key) == result && *result == 27 + (int)i) ++*result;
    });
    if (count != 30 || dispatch_get_specific(&key)) return 14;
    dispatch_release(child);

    // Explicit attributes take precedence over a global queue's QoS.
    dispatch_queue_t qos = dispatch_queue_create_with_target("sdk.utility", attr, workers);
    if (dispatch_queue_get_qos_class(qos, &priority) != QOS_CLASS_UTILITY || priority != -4) return 15;
    dispatch_release(qos);

    // Key destructors use the default global queue. A queue finalizer uses
    // its actual target and cannot run until that target resumes.
    dispatch_queue_t target = dispatch_queue_create("sdk.finalize", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t client = dispatch_queue_create_with_target("sdk.client", DISPATCH_QUEUE_SERIAL, target);
    struct cleanup keys = {dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), done};
    struct cleanup finalizer = {target, done};
    dispatch_suspend(target);
    dispatch_queue_set_specific(client, &key, &keys, check_cleanup);
    dispatch_queue_set_specific(client, &key, NULL, NULL);
    if (dispatch_semaphore_wait(done, deadline())) return 16;
    dispatch_set_context(client, &finalizer);
    dispatch_set_finalizer_f(client, check_cleanup);
    // Release the last external reference before this block starts, as in
    // dispatch/context_for_key. Its queue and keys must still be usable.
    struct cleanup *saved = &keys;
    dispatch_async(client, ^{
        dispatch_queue_set_specific(client, &key, saved, check_cleanup);
        if (dispatch_get_specific(&key) == saved) dispatch_semaphore_signal(done);
    });
    dispatch_release(client);
    if (!dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) return 17;
    dispatch_resume(target);
    // Block, key destructor and queue finalizer each signal exactly once.
    for (int i = 0; i < 3; ++i) if (dispatch_semaphore_wait(done, deadline())) return 18;

    // Groups and semaphores start active. An explicitly assigned target also
    // controls when their finalizers may use the associated context.
    dispatch_suspend(target);
    dispatch_group_t idle = dispatch_group_create();
    dispatch_semaphore_t latch = dispatch_semaphore_create(0);
    dispatch_object_t objects[] = {idle, latch};
    for (int i = 0; i < 2; ++i) {
        dispatch_activate(objects[i]);
        dispatch_set_target_queue(objects[i], target);
        dispatch_set_context(objects[i], &finalizer);
        dispatch_set_finalizer_f(objects[i], check_cleanup);
        dispatch_release(objects[i]);
    }
    if (!dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) return 33;
    dispatch_resume(target);
    for (int i = 0; i < 2; ++i) if (dispatch_semaphore_wait(done, deadline())) return 34;
    dispatch_release(target);
    dispatch_release(done);
    puts("SDK dispatch passed");
    return 0;
}
