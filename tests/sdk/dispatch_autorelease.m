#import <objc/NSObject.h>
#include <dispatch/dispatch.h>
#include <stdio.h>

@interface DispatchPoolProbe : NSObject {
    unsigned *retired;
}
- (instancetype)initWithCounter:(unsigned *)counter;
@end

@implementation DispatchPoolProbe
- (instancetype)initWithCounter:(unsigned *)counter {
    self = [super init];
    if (self) retired = counter;
    return self;
}
- (void)dealloc {
    ++*retired;
    [super dealloc];
}
@end

static void defer_release(unsigned *counter) {
    [[[DispatchPoolProbe alloc] initWithCounter:counter] autorelease];
}

int main(void) {
    dispatch_queue_t serial = dispatch_queue_create("sdk.pool", DISPATCH_QUEUE_SERIAL_WITH_AUTORELEASE_POOL);
    dispatch_queue_t child = dispatch_queue_create_with_target("sdk.child", DISPATCH_QUEUE_SERIAL, serial);
    dispatch_queue_t concurrent = dispatch_queue_create("sdk.parallel", DISPATCH_QUEUE_CONCURRENT_WITH_AUTORELEASE_POOL);
    dispatch_workloop_t loop = dispatch_workloop_create("sdk.workloop");
    dispatch_workloop_t manual = dispatch_workloop_create_inactive("sdk.manual");
    dispatch_group_t group = dispatch_group_create();
    if (!serial || !child || !concurrent || !loop || !manual || !group) return 1;
    dispatch_workloop_set_autorelease_frequency(manual, DISPATCH_AUTORELEASE_FREQUENCY_NEVER);
    dispatch_activate(manual);

    // The following item on the same serial queue must see the inherited
    // pool drain. Group completion alone need not wait for a pool pop.
    static unsigned first, started, seen;
    dispatch_group_async(group, child, ^{
        defer_release(&first);
        started = first == 0;
    });
    dispatch_group_async(group, child, ^{ seen = first; });
    if (dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) return 2;
    if (!started || seen != 1) return 3;

    static unsigned outer, inner, nested, synchronous, barrier, unpooled;
    @autoreleasepool {
        dispatch_sync(serial, ^{ defer_release(&synchronous); });
        dispatch_barrier_sync(concurrent, ^{ defer_release(&barrier); });
        dispatch_async_and_wait(manual, ^{ defer_release(&unpooled); });
        dispatch_async_and_wait(serial, ^{
            defer_release(&outer);
            dispatch_async_and_wait(loop, ^{ defer_release(&inner); });
            nested = inner == 1 && outer == 0;
        });
        if (!nested || outer != 1 || inner != 1) return 4;
        if (synchronous || barrier || unpooled) return 5;
    }
    if (synchronous != 1 || barrier != 1 || unpooled != 1) return 6;

    static unsigned iterations, out_of_order, parallel[12];
    dispatch_apply(5, serial, ^(size_t index) {
        if (iterations != index) ++out_of_order;
        defer_release(&iterations);
    });
    if (iterations != 5 || out_of_order) return 7;
    dispatch_apply(12, concurrent, ^(size_t index) { defer_release(&parallel[index]); });
    for (unsigned index = 0; index < 12; ++index)
        if (parallel[index] != 1) return 8;

    dispatch_release(group);
    dispatch_release(manual);
    dispatch_release(loop);
    dispatch_release(concurrent);
    dispatch_release(child);
    dispatch_release(serial);
    puts("SDK dispatch autorelease passed");
    return 0;
}
