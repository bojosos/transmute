#include <dispatch/dispatch.h>
#include <dispatch/private.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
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

static int check_reaped_process(dispatch_queue_t queue, dispatch_semaphore_t done) {
    char *args[] = {"/bin/sh", "-c", "exit 0", NULL};
    pid_t pid;
    int status;
    if (posix_spawn(&pid, args[0], NULL, NULL, args, NULL) || waitpid(pid, &status, 0) != pid ||
        !WIFEXITED(status) || WEXITSTATUS(status)) return 76;
    enum { observers = 3 };
    struct state { int registered[observers], events[observers], failed; } state = {0}, *s = &state;
    dispatch_source_t sources[observers];
    for (int i = 0; i < observers; ++i) {
        dispatch_source_t source = sources[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, pid, DISPATCH_PROC_EXIT, queue);
        if (!source || dispatch_source_testcancel(source)) return 77;
        dispatch_source_set_registration_handler(source, ^{ ++s->registered[i]; });
        dispatch_source_set_event_handler(source, ^{
            dispatch_assert_queue(queue);
            if (s->registered[i] != 1 || ++s->events[i] != 1 || dispatch_source_testcancel(source) ||
                dispatch_source_get_data(source) != DISPATCH_PROC_EXIT || dispatch_source_get_handle(source) != (uintptr_t)pid)
                s->failed = 1;
            dispatch_source_cancel(source);
        });
        dispatch_source_set_cancel_handler(source, ^{
            if (s->events[i] != 1) s->failed = 1;
            dispatch_semaphore_signal(done);
        });
        dispatch_resume(source);
    }
    for (int i = 0; i < observers; ++i) if (dispatch_semaphore_wait(done, deadline())) return 78;
    for (int i = 0; i < observers; ++i) dispatch_release(sources[i]);
    return s->failed ? 79 : 0;
}

static int check_reader_barriers(dispatch_semaphore_t done) {
    uint32_t limit = 0, by_mib = 0;
    size_t size = sizeof(limit), count = CTL_MAXNAME;
    int mib[CTL_MAXNAME];
    if (sysctlbyname("kern.wq_max_threads", &limit, &size, NULL, 0) || size != sizeof(limit) || limit <= 2 ||
        sysctlnametomib("kern.wq_max_threads", mib, &count) || sysctl(mib, (unsigned)count, &by_mib, &size, NULL, 0) ||
        by_mib != limit) return 80;
    dispatch_queue_t workers = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, DISPATCH_QUEUE_OVERCOMMIT);
    if (!workers) return 81;
    dispatch_queue_t writers = dispatch_queue_create("sdk.writers", DISPATCH_QUEUE_CONCURRENT);
    dispatch_queue_t readers = dispatch_queue_create_with_target("sdk.readers", DISPATCH_QUEUE_CONCURRENT, writers);
    dispatch_group_t group = dispatch_group_create();
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    struct state { _Atomic int active, writes, failed; } state = {0}, *s = &state;

    // Let several synchronous readers enter together. A barrier on the
    // target must wait for every caller and precede the next child reader.
    unsigned n = limit - 2 < 3 ? limit - 2 : 3;
    for (unsigned i = 0; i < n; ++i) {
        dispatch_group_async(group, workers, ^{
            pthread_t caller = pthread_self();
            dispatch_sync(readers, ^{
                dispatch_assert_queue(readers);
                dispatch_assert_queue(writers);
                if (!pthread_equal(caller, pthread_self())) s->failed = 1;
                ++s->active;
                dispatch_semaphore_signal(done);
                if (dispatch_semaphore_wait(release, deadline())) s->failed = 1;
                --s->active;
            });
        });
    }
    for (unsigned i = 0; i < n; ++i) if (dispatch_semaphore_wait(done, deadline())) return 82;
    if (s->active != (int)n) return 83;
    dispatch_barrier_async(writers, ^{
        dispatch_assert_queue_barrier(writers);
        if (s->active) s->failed = 1;
        ++s->writes;
    });
    dispatch_group_async(group, workers, ^{
        pthread_t caller = pthread_self();
        dispatch_sync(readers, ^{
            if (s->writes != 1 || !pthread_equal(caller, pthread_self())) s->failed = 1;
        });
    });
    for (unsigned i = 0; i < n; ++i) dispatch_semaphore_signal(release);
    if (dispatch_group_wait(group, deadline()) || s->failed || s->writes != 1) return 84;

    // A child drainer that is already inside the target must not take later
    // work ahead of a target barrier. Limit it to one active item.
    dispatch_queue_set_width(readers, 1);
    dispatch_async(readers, ^{
        dispatch_assert_queue_barrier(readers);
        dispatch_semaphore_signal(done);
        if (dispatch_semaphore_wait(release, deadline())) s->failed = 1;
    });
    if (dispatch_semaphore_wait(done, deadline())) return 85;
    dispatch_barrier_async(writers, ^{ ++s->writes; });
    dispatch_async(readers, ^{
        if (s->writes != 2) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_signal(release);
    if (dispatch_semaphore_wait(done, deadline()) || s->failed) return 86;
    dispatch_barrier_sync(writers, ^{ dispatch_assert_queue_barrier(writers); });
    dispatch_release(release);
    dispatch_release(group);
    dispatch_release(readers);
    dispatch_release(writers);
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

static int check_path_channels(dispatch_queue_t queue, dispatch_semaphore_t done) {
    char name[] = "/tmp/alchemy-io-XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || close(fd) || unlink(name)) return 57;
    struct state { int failed, cleanups; } state = {0}, *s = &state;
    void (^cleanup)(int) = ^(int error) {
        dispatch_assert_queue(queue);
        if (error) s->failed = 1;
        ++s->cleanups;
        dispatch_semaphore_signal(done);
    };
    dispatch_io_t out = dispatch_io_create_with_path(DISPATCH_IO_RANDOM, name, O_CREAT | O_RDWR, 0600, queue, cleanup);
    if (!out || dispatch_io_get_descriptor(out) != -1 || !access(name, F_OK)) return 58;
    dispatch_io_barrier(out, ^{
        if (dispatch_io_get_descriptor(out) < 0) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, deadline()) || s->failed || access(name, F_OK)) return 59;
    dispatch_data_t bytes = dispatch_data_create("xyz", 3, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    dispatch_io_write(out, 0, bytes, queue, ^(bool finished, dispatch_data_t remaining, int error) {
        if (error || (finished && remaining && dispatch_data_get_size(remaining))) s->failed = 1;
        if (finished) dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, deadline()) || s->failed) return 60;
    dispatch_io_t in = dispatch_io_create_with_io(DISPATCH_IO_STREAM, out, queue, cleanup);
    dispatch_release(out);
    if (!in || dispatch_semaphore_wait(done, deadline()) || s->failed || s->cleanups != 1) return 61;
    // The derived path channel owns an independent open after the first closes.
    dispatch_io_set_low_water(in, 3);
    dispatch_io_read(in, 0, 3, queue, ^(bool finished, dispatch_data_t data, int error) {
        const void *buf = NULL;
        size_t length = 0;
        dispatch_data_t map = data ? dispatch_data_create_map(data, &buf, &length) : NULL;
        if (error || !finished || length != 3 || memcmp(buf, "xyz", 3)) s->failed = 1;
        if (map) dispatch_release(map);
        if (finished) dispatch_semaphore_signal(done);
    });
    dispatch_release(in);
    if (dispatch_semaphore_wait(done, deadline()) || dispatch_semaphore_wait(done, deadline()) ||
        s->failed || s->cleanups != 2) return 62;

    // A valid path that cannot be opened is an operation failure. The write
    // returns the complete payload, and cleanup still reports success.
    out = dispatch_io_create_with_path(DISPATCH_IO_RANDOM, name, O_CREAT | O_EXCL | O_RDWR, 0600, queue, cleanup);
    if (!out) return 63;
    dispatch_io_write(out, 0, bytes, queue, ^(bool finished, dispatch_data_t remaining, int error) {
        if (!finished || error != EEXIST || !remaining || dispatch_data_get_size(remaining) != 3) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    dispatch_release(bytes);
    dispatch_release(out);
    if (dispatch_semaphore_wait(done, deadline()) || dispatch_semaphore_wait(done, deadline()) ||
        s->failed || s->cleanups != 3 || unlink(name)) return 64;

    // A missing input path fails during setup, even with no operation queued.
    in = dispatch_io_create_with_path(DISPATCH_IO_STREAM, name, O_RDONLY, 0, queue, ^(int error) {
        if (error != ENOENT) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    if (!in || dispatch_semaphore_wait(done, deadline()) || s->failed) return 65;
    dispatch_release(in);
    dispatch_sync(queue, ^{});
    return dispatch_semaphore_wait(done, DISPATCH_TIME_NOW) ? 0 : 66;
}

static int check_shared_channels(dispatch_queue_t queue, dispatch_semaphore_t done) {
    char name[] = "/tmp/alchemy-shared-io-XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || unlink(name) || write(fd, "X", 1) != 1) return 67;
    struct state { int failed, next, closed, returned; } state = {0}, *s = &state;
    dispatch_io_t out = dispatch_io_create(DISPATCH_IO_RANDOM, fd, queue, ^(int error) {
        if (error || close(fd)) s->failed = 1;
        s->closed = 1;
        dispatch_semaphore_signal(done);
    });
    dispatch_data_t bytes = dispatch_data_create("Q", 1, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    dispatch_io_write(out, 0, bytes, queue, ^(bool finished, dispatch_data_t remaining, int error) {
        if (error || remaining) s->failed = 1;
        if (finished) dispatch_semaphore_signal(done);
    });
    dispatch_release(bytes);
    if (dispatch_semaphore_wait(done, deadline()) || s->failed) return 68;
    dispatch_io_t stream = dispatch_io_create_with_io(DISPATCH_IO_STREAM, out, queue, NULL);
    dispatch_io_t sibling = dispatch_io_create(DISPATCH_IO_STREAM, fd, queue, NULL);
    if (!stream || !sibling) return 69;
    dispatch_release(out);
    // The borrowed fd remains under control of the other channels. This
    // barrier observes the random write relative to the original position.
    dispatch_io_barrier(stream, ^{
        char pair[2];
        if (s->closed || pread(fd, pair, sizeof pair, 0) != 2 || memcmp(pair, "XQ", 2) ||
            lseek(fd, 0, SEEK_CUR) != 1) s->failed = 1;
    });
    enum { count = 16 };
    for (int i = 0; i < count; ++i) {
        // Even a separately created channel shares the descriptor barrier.
        if (i == count / 2) dispatch_io_barrier(sibling, ^{
            if (lseek(fd, 0, SEEK_CUR) != 1 + (off_t)(count / 2 * sizeof(int))) s->failed = 1;
        });
        dispatch_data_t part = dispatch_data_create(&i, sizeof i, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        dispatch_io_write(stream, 0, part, queue, ^(bool finished, dispatch_data_t remaining, int error) {
            if (error || remaining || !finished || i != s->next++) s->failed = 1;
        });
        dispatch_release(part);
    }
    dispatch_release(sibling);
    dispatch_io_barrier(stream, ^{
        int records[count];
        if (pread(fd, records, sizeof records, 1) != (ssize_t)sizeof records) s->failed = 1;
        else for (int i = 0; i < count; ++i) if (records[i] != i) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, deadline()) || s->failed || s->closed || s->next != count) return 69;
    dispatch_io_close(stream, 0);
    if (dispatch_semaphore_wait(done, deadline()) || s->failed || !s->closed) return 70;
    dispatch_sync(queue, ^{
        dispatch_io_read(stream, 0, 1, queue, ^(bool finished, dispatch_data_t data, int error) {
            if (!s->returned || !finished || data || error != ECANCELED) s->failed = 1;
            dispatch_semaphore_signal(done);
        });
        s->returned = 1;
    });
    dispatch_release(stream);
    return dispatch_semaphore_wait(done, deadline()) || s->failed ? 71 : 0;
}

static int check_channel_interval(dispatch_queue_t queue, dispatch_semaphore_t done) {
    int fds[2];
    if (pipe(fds) || write(fds[1], "I", 1) != 1) return 72;
    struct state { int failed, partial, tick; } state = {0}, *s = &state;
    dispatch_io_t invalid = dispatch_io_create(DISPATCH_IO_RANDOM, fds[0], queue, ^(int error) {
        if (error != ESPIPE) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    if (!invalid || dispatch_semaphore_wait(done, deadline()) || s->failed) return 73;
    dispatch_release(invalid);

    // The writer remains open, so the one available byte is below the water
    // mark. A strict interval delivers it, then an empty progress callback.
    dispatch_io_t in = dispatch_io_create(DISPATCH_IO_STREAM, fds[0], queue, ^(int error) {
        if (error) s->failed = 1;
        dispatch_semaphore_signal(done);
    });
    dispatch_io_set_low_water(in, 2);
    dispatch_io_set_interval(in, 10 * NSEC_PER_MSEC, DISPATCH_IO_STRICT_INTERVAL);
    dispatch_io_read(in, 0, 2, queue, ^(bool finished, dispatch_data_t part, int error) {
        if (finished) {
            if (part || error != ECANCELED) s->failed = 1;
            dispatch_semaphore_signal(done);
        } else if (error || !part) {
            s->failed = 1;
            dispatch_io_close(in, DISPATCH_IO_STOP);
        } else if (dispatch_data_get_size(part)) {
            if (s->partial || dispatch_data_get_size(part) != 1) s->failed = 1;
            s->partial = 1;
        } else if (s->partial) {
            s->tick = 1;
            dispatch_io_close(in, DISPATCH_IO_STOP);
        }
    });
    if (dispatch_semaphore_wait(done, deadline())) return 74;
    dispatch_release(in);
    if (dispatch_semaphore_wait(done, deadline()) || s->failed || !s->partial || !s->tick ||
        close(fds[0]) || close(fds[1])) return 75;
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
    error = check_reaped_process(queue, done);
    if (error) return error;
    error = check_reader_barriers(done);
    if (error) return error;
    error = check_channel(queue, done);
    if (error) return error;
    error = check_path_channels(queue, done);
    if (error) return error;
    error = check_shared_channels(queue, done);
    if (error) return error;
    error = check_channel_interval(queue, done);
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
