#ifndef ALCHEMY_NSOPERATION_H
#define ALCHEMY_NSOPERATION_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSInvocation;
typedef NSInteger NSOperationQueuePriority;
enum {
    NSOperationQueuePriorityVeryLow = -8,
    NSOperationQueuePriorityLow = -4,
    NSOperationQueuePriorityNormal = 0,
    NSOperationQueuePriorityHigh = 4,
    NSOperationQueuePriorityVeryHigh = 8,
    NSOperationQueueDefaultMaxConcurrentOperationCount = -1
};

@interface NSOperation : NSObject
- (void)start;
- (void)main;
- (void)cancel;
- (void)waitUntilFinished;
@property (readonly, getter=isCancelled) BOOL cancelled;
@property (readonly, getter=isExecuting) BOOL executing;
@property (readonly, getter=isFinished) BOOL finished;
@property (readonly, getter=isConcurrent) BOOL concurrent;
@property (readonly, getter=isAsynchronous) BOOL asynchronous;
@property (readonly, getter=isReady) BOOL ready;
- (void)addDependency:(NSOperation *)operation;
- (void)removeDependency:(NSOperation *)operation;
@property (readonly) NSArray<NSOperation *> *dependencies;
@property (copy) NSString *name;
@property NSOperationQueuePriority queuePriority;
@property NSQualityOfService qualityOfService;
#ifdef __BLOCKS__
@property (copy) void (^completionBlock)(void);
#endif
@end

@interface NSBlockOperation : NSOperation
#ifdef __BLOCKS__
+ (instancetype)blockOperationWithBlock:(void (^)(void))block;
- (void)addExecutionBlock:(void (^)(void))block;
@property (readonly) NSArray<void (^)(void)> *executionBlocks;
#endif
@end

@interface NSInvocationOperation : NSOperation
- (instancetype)initWithTarget:(id)target selector:(SEL)selector object:(id)object;
- (instancetype)initWithInvocation:(NSInvocation *)invocation;
@property (readonly) NSInvocation *invocation;
@property (readonly) id result;
@end

struct dispatch_queue_s;
@interface NSOperationQueue : NSObject
+ (NSOperationQueue *)mainQueue;
@property (copy) NSString *name;
@property NSQualityOfService qualityOfService;
@property NSInteger maxConcurrentOperationCount;
@property (getter=isSuspended) BOOL suspended;
@property struct dispatch_queue_s *underlyingQueue;
@property (readonly) NSUInteger operationCount;
@property (readonly) NSArray<NSOperation *> *operations;
- (void)addOperation:(NSOperation *)operation;
- (void)addOperations:(NSArray<NSOperation *> *)operations waitUntilFinished:(BOOL)wait;
#ifdef __BLOCKS__
- (void)addOperationWithBlock:(void (^)(void))block;
#endif
- (void)cancelAllOperations;
- (void)waitUntilAllOperationsAreFinished;
@end
#endif
#endif
