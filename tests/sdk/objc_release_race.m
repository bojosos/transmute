#import <objc/NSObject.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdio.h>

typedef struct {
    pthread_t writer, finalizer;
    unsigned observed, destroyed, completed;
} Report;

@interface ReleaseProbe : NSObject {
    Report *report;
    unsigned payload;
}
- (instancetype)initWithReport:(Report *)result;
- (void)publishAndRelease:(unsigned)value;
@end

@implementation ReleaseProbe
- (instancetype)initWithReport:(Report *)result {
    self = [super init];
    if (self) report = result;
    return self;
}
- (void)publishAndRelease:(unsigned)value {
    payload = value;
    [self release];
}
- (void)dealloc {
    report->observed = payload;
    report->finalizer = pthread_self();
    ++report->destroyed;
    [super dealloc];
}
@end

int main(void) {
    enum { pairs = 32 };
    static Report reports[pairs][2];
    const pthread_t main_thread = pthread_self();
    // Independent queues let both blocks start even on a single-core host.
    dispatch_queue_t queues[] = {
        dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0),
        dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0),
    };
    dispatch_group_t group = dispatch_group_create();
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    dispatch_semaphore_t start = dispatch_semaphore_create(0);
    if (!queues[0] || !queues[1] || !group || !ready || !start) return 1;

    for (unsigned pair = 0; pair < pairs; ++pair) {
        Report *result = reports[pair];
        ReleaseProbe *objects[2];
        for (unsigned i = 0; i < 2; ++i) {
            objects[i] = [[ReleaseProbe alloc] initWithReport:&result[i]];
            if (!objects[i]) return 2;
            [objects[i] retain]; // publishing worker
            [objects[i] retain]; // opposite worker
        }

        const dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC);
        for (unsigned i = 0; i < 2; ++i) {
            // Capture raw addresses so Block_copy cannot retain the probes.
            void *own = objects[i];
            void *other = objects[1 - i];
            dispatch_group_async(group, queues[i], ^{
                result[i].writer = pthread_self();
                dispatch_semaphore_signal(ready);
                if (dispatch_semaphore_wait(start, deadline)) return;
                // A publishes A before dropping B. B publishes B before
                // dropping A. At least one final release must cross workers.
                // No extra synchronization publishes the payload for us.
                [(ReleaseProbe *)own publishAndRelease:2 * pair + i + 1];
                [(ReleaseProbe *)other release];
                ++result[i].completed;
            });
        }
        if (dispatch_semaphore_wait(ready, deadline) || dispatch_semaphore_wait(ready, deadline)) return 3;
        if (pthread_equal(result[0].writer, result[1].writer)) return 4;
        for (unsigned i = 0; i < 2; ++i) {
            if (pthread_equal(result[i].writer, main_thread) || [objects[i] retainCount] != 3) return 5;
            [objects[i] release];
        }
        dispatch_semaphore_signal(start);
        dispatch_semaphore_signal(start);
        if (dispatch_group_wait(group, deadline)) return 6;

        unsigned crossed = 0;
        for (unsigned i = 0; i < 2; ++i) {
            if (result[i].completed != 1 || result[i].destroyed != 1) return 7;
            if (result[i].observed != 2 * pair + i + 1) return 8;
            if (pthread_equal(result[i].finalizer, result[1 - i].writer)) ++crossed;
            else if (!pthread_equal(result[i].finalizer, result[i].writer)) return 9;
        }
        if (!crossed) return 10;
    }

    dispatch_release(start);
    dispatch_release(ready);
    dispatch_release(group);
    puts("SDK Objective-C concurrent release passed");
    return 0;
}
