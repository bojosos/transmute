#import <Foundation/NSLock.h>
#import <Foundation/NSOperation.h>
#import <Foundation/NSThread.h>
#include <stdio.h>

@interface DetachedProbe : NSObject {
@public
    NSCondition *condition;
    NSThread *worker;
    BOOL valid, exited;
}
- (void)work:(id)argument;
- (void)leaving:(NSNotification *)notice;
@end

@implementation DetachedProbe
- (void)dealloc {
    [worker release];
    [condition release];
    [super dealloc];
}
- (void)work:(id)argument {
    [condition lock];
    worker = [[NSThread currentThread] retain];
    valid = [argument isEqual:@"payload"] && [worker isExecuting] && ![worker isMainThread];
    [[worker threadDictionary] setObject:@"worker" forKey:@"role"];
    [condition unlock];
}
- (void)leaving:(NSNotification *)notice {
    [condition lock];
    if ([notice object] == worker) {
        valid = valid && [NSThread currentThread] == worker &&
                [[[worker threadDictionary] objectForKey:@"role"] isEqual:@"worker"];
        exited = YES;
        [condition signal];
    }
    [condition unlock];
}
@end

static int detached_handoff(int block) {
    DetachedProbe *probe = [[DetachedProbe alloc] init];
    NSCondition *condition = probe->condition = [[NSCondition alloc] init];
    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    [center addObserver:probe selector:@selector(leaving:) name:NSThreadWillExitNotification object:nil];
    if (block) [NSThread detachNewThreadWithBlock:^{ [probe work:@"payload"]; }];
    else [NSThread detachNewThreadSelector:@selector(work:) toTarget:probe withObject:@"payload"];
    [condition lock];
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5];
    while (!probe->exited && [condition waitUntilDate:deadline]) {}
    BOOL observed = probe->exited && probe->valid;
    [condition unlock];
    [center removeObserver:probe];
    if (!observed) { [probe release]; return 0; }
    for (int i = 0; i < 500 && ![probe->worker isFinished]; ++i) [NSThread sleepForTimeInterval:0.01];
    BOOL finished = [probe->worker isFinished] && ![probe->worker isExecuting];
    [probe release];
    return finished;
}

static int thread_handoff(void) {
    NSCondition *condition = [[NSCondition alloc] init];
    __block int answer = 0;
    NSThread *worker = [[NSThread alloc] initWithBlock:^{
        [condition lock];
        NSThread *self = [NSThread currentThread];
        answer = ![self isMainThread] && [self.name isEqualToString:@"worker"] ? 42 : -1;
        [condition signal];
        [condition unlock];
    }];
    worker.name = @"worker";
    worker.stackSize = 1u << 20;
    [condition lock];
    [worker start];
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5];
    while (!answer && [condition waitUntilDate:deadline]) {}
    int observed = answer;
    [condition unlock];
    for (int i = 0; i < 500 && ![worker isFinished]; ++i) [NSThread sleepForTimeInterval:0.01];
    BOOL finished = [worker isFinished] && ![worker isExecuting];
    [worker release];
    [condition release];
    return finished && observed == 42;
}

int main(void) {
    @autoreleasepool {
        if (![NSThread isMainThread] || [NSThread currentThread] != [NSThread mainThread]) return 1;
        NSLock *lock = [[NSLock alloc] init];
        lock.name = @"writer";
        if (![lock.name isEqualToString:@"writer"] || ![lock tryLock]) return 2;
        [lock unlock];
        [lock release];
        NSRecursiveLock *recursive = [[NSRecursiveLock alloc] init];
        [recursive lock];
        if (![recursive tryLock]) return 3;
        [recursive unlock];
        [recursive unlock];
        [recursive release];
        NSConditionLock *gate = [[NSConditionLock alloc] initWithCondition:7];
        if ([gate tryLockWhenCondition:6] || ![gate tryLockWhenCondition:7]) return 4;
        [gate unlockWithCondition:8];
        if (gate.condition != 8) return 5;
        [gate release];
        if (!thread_handoff()) return 6;
        if (!detached_handoff(0) || !detached_handoff(1)) return 12;

        static int value;
        NSBlockOperation *produce = [NSBlockOperation blockOperationWithBlock:^{ value = 21; }];
        NSBlockOperation *consume = [NSBlockOperation blockOperationWithBlock:^{ value *= 2; }];
        [consume addDependency:produce];
        if (consume.ready || !produce.ready || consume.dependencies.count != 1) return 7;
        NSOperationQueue *queue = [[NSOperationQueue alloc] init];
        queue.name = @"serial";
        queue.maxConcurrentOperationCount = 1;
        queue.suspended = YES;
        [queue addOperations:@[consume, produce] waitUntilFinished:NO];
        if (!queue.suspended || queue.operationCount != 2 || queue.operations.count != 2 || value) return 8;
        queue.suspended = NO;
        [queue waitUntilAllOperationsAreFinished];
        if (queue.operationCount || value != 42 || !produce.finished || !consume.finished) return 9;
        NSBlockOperation *cancelled = [NSBlockOperation blockOperationWithBlock:^{ value = -1; }];
        [cancelled cancel];
        [queue addOperation:cancelled];
        [queue waitUntilAllOperationsAreFinished];
        if (!cancelled.cancelled || !cancelled.finished || value != 42) return 10;
        [queue release];

        NSInvocationOperation *append = [[NSInvocationOperation alloc] initWithTarget:@"run"
            selector:@selector(stringByAppendingString:) object:@"ning"];
        [append start];
        if (!append.finished || ![append.result isEqualToString:@"running"]) return 11;
        [append release];
    }
    puts("SDK operations passed");
    return 0;
}
