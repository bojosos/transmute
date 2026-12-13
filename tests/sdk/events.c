#include <sys/event.h>
#include <CoreServices/FSEvents.h>
#include <stddef.h>
#include <stdio.h>
#include <unistd.h>

_Static_assert(sizeof(struct kevent) == 32 && _Alignof(struct kevent) == 4, "Darwin kevent ABI");
_Static_assert(sizeof(struct kevent64_s) == 48 && offsetof(struct kevent64_s, ext) == 32, "Darwin kevent64 ABI");

static void changed(ConstFSEventStreamRef stream, void *context, size_t count, void *paths,
                    const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    (void)stream; (void)context; (void)count; (void)paths; (void)flags; (void)ids;
}

static int check_stream(void) {
    const void *root = CFSTR("/tmp");
    CFArrayRef paths = CFArrayCreate(NULL, &root, 1, &kCFTypeArrayCallBacks);
    if (!paths) return 0;
    FSEventStreamRef stream = FSEventStreamCreate(NULL, changed, NULL, paths,
        kFSEventStreamEventIdSinceNow, 0.1, kFSEventStreamCreateFlagFileEvents);
    CFRelease(paths);
    if (!stream) return 0;
    CFArrayRef watching = FSEventStreamCopyPathsBeingWatched(stream);
    int ok = FSEventStreamGetDeviceBeingWatched(stream) == 0 && watching &&
        CFArrayGetCount(watching) == 1 && CFEqual(root, CFArrayGetValueAtIndex(watching, 0));
    if (watching) CFRelease(watching);
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
    return ok;
}

int main(void) {
    const struct timespec poll = {0, 0}, limit = {2, 0};
    int q = kqueue(), tag = 0;
    if (q < 0) return 1;
    struct kevent changes[2], event;
    const uintptr_t wake = UINT64_C(0x100000002);
    EV_SET(changes, wake, EVFILT_USER, EV_ADD | EV_CLEAR | EV_RECEIPT, 0, 0, NULL);
    if (kevent(q, changes, 1, &event, 1, &poll) != 1 || !(event.flags & EV_ERROR) || event.data) return 2;
    EV_SET(changes, wake, EVFILT_USER, 0, NOTE_FFCOPY | 2, 0, NULL);
    EV_SET(changes + 1, wake, EVFILT_USER, 0, NOTE_FFOR | 8 | NOTE_TRIGGER, -17, &tag);
    if (kevent(q, changes, 2, &event, 1, &limit) != 1 || event.filter != EVFILT_USER ||
        event.ident != wake || event.fflags != 10 || event.data != -17 || event.udata != &tag) return 3;
    if (kevent(q, NULL, 0, &event, 1, &poll) != 0) return 4;

    // A disabled user event keeps its trigger until re-enabled. FFNOP keeps the flag bits.
    EV_SET(changes, wake, EVFILT_USER, EV_DISABLE, NOTE_FFAND | 8 | NOTE_TRIGGER, 0, NULL);
    if (kevent(q, changes, 1, &event, 1, &poll) != 0) return 5;
    EV_SET(changes, wake, EVFILT_USER, EV_ENABLE, NOTE_FFNOP | 1, 23, &tag);
    if (kevent(q, changes, 1, &event, 1, &poll) != 1 || event.fflags != 8 || event.data != 23) return 6;
    EV_SET(changes, wake, EVFILT_USER, EV_DELETE, 0, 0, NULL);
    if (kevent(q, changes, 1, NULL, 0, NULL)) return 7;

    int fds[2];
    if (pipe(fds)) return 8;
    EV_SET(changes, fds[0], EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, &tag);
    if (kevent(q, changes, 1, NULL, 0, NULL) || write(fds[1], "app", 3) != 3) return 9;
    if (kevent(q, NULL, 0, &event, 1, &limit) != 1 || event.filter != EVFILT_READ ||
        event.data != 3 || event.udata != &tag || kevent(q, NULL, 0, &event, 1, &poll)) return 10;
    if (close(fds[0]) || close(fds[1]) || close(q)) return 11;

    struct kevent64_s timer, tick;
    q = kqueue();
    EV_SET64(&timer, 42, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_USECONDS, 1000, &tag, 0, 0);
    if (kevent64(q, &timer, 1, &tick, 1, 0, &limit) != 1 || tick.filter != EVFILT_TIMER ||
        tick.data != 1 || tick.udata != (uintptr_t)&tag) return 12;
    if (kevent64(q, NULL, 0, &tick, 1, KEVENT_FLAG_IMMEDIATE, NULL)) return 13;
    EV_SET64(&timer, wake, EVFILT_USER, EV_ADD | EV_DISPATCH, NOTE_TRIGGER, -1, &tag, 0, 0);
    if (kevent64(q, &timer, 1, &tick, 1, KEVENT_FLAG_IMMEDIATE, NULL) != 1 ||
        tick.data != -1 || tick.ext[0] || tick.ext[1] || tick.udata != (uintptr_t)&tag) return 14;
    if (kevent64(q, NULL, 0, &tick, 1, KEVENT_FLAG_IMMEDIATE, NULL)) return 15;
    EV_SET64(&timer, wake, EVFILT_USER, EV_ENABLE, 0, 7, &tag, 0, 0);
    if (kevent64(q, &timer, 1, &tick, 1, KEVENT_FLAG_IMMEDIATE, NULL) != 1 || tick.data != 7 || close(q)) return 16;
    if (!check_stream()) return 17;
    puts("SDK events passed");
    return 0;
}
