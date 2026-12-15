/* MIT-licensed, project-authored declarations for Alchemy's bounded guest ABI. */
#ifndef _OBJC_NSOBJECT_H_
#define _OBJC_NSOBJECT_H_
#include "NSObjCRuntime.h"
#ifdef __OBJC__
@class NSString, NSInvocation, NSMethodSignature;
struct _NSZone;
@protocol NSObject
- (Class)class;
@property (readonly) Class superclass;
- (instancetype)self;
- (instancetype)retain OBJC_ARC_UNAVAILABLE;
- (oneway void)release OBJC_ARC_UNAVAILABLE;
- (instancetype)autorelease OBJC_ARC_UNAVAILABLE;
- (NSUInteger)retainCount OBJC_ARC_UNAVAILABLE;
- (struct _NSZone *)zone OBJC_ARC_UNAVAILABLE;
- (BOOL)isEqual:(id)object;
@property (readonly) NSUInteger hash;
@property (readonly, copy) NSString *description;
- (BOOL)isProxy;
- (BOOL)respondsToSelector:(SEL)selector;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)isMemberOfClass:(Class)cls;
- (BOOL)conformsToProtocol:(Protocol *)protocol;
- (id)performSelector:(SEL)selector;
- (id)performSelector:(SEL)selector withObject:(id)object;
- (id)performSelector:(SEL)selector withObject:(id)first withObject:(id)second;
@optional
@property (readonly, copy) NSString *debugDescription;
@end
OBJC_ROOT_CLASS
@interface NSObject <NSObject> { Class isa OBJC_ISA_AVAILABILITY; }
+ (void)initialize;
+ (instancetype)alloc;
+ (instancetype)allocWithZone:(struct _NSZone *)zone;
+ (instancetype)new;
+ (Class)class;
+ (Class)superclass;
+ (NSUInteger)hash;
+ (NSString *)description;
+ (NSString *)debugDescription;
+ (BOOL)instancesRespondToSelector:(SEL)selector;
+ (BOOL)isSubclassOfClass:(Class)cls;
+ (BOOL)conformsToProtocol:(Protocol *)protocol;
#if NS_ENFORCE_NSOBJECT_DESIGNATED_INITIALIZER
- (instancetype)init NS_DESIGNATED_INITIALIZER;
#else
- (instancetype)init;
#endif
- (void)dealloc;
- (id)copy;
- (id)mutableCopy;
- (IMP)methodForSelector:(SEL)selector;
+ (IMP)instanceMethodForSelector:(SEL)selector;
+ (BOOL)resolveClassMethod:(SEL)selector;
+ (BOOL)resolveInstanceMethod:(SEL)selector;
- (void)doesNotRecognizeSelector:(SEL)selector;
- (id)forwardingTargetForSelector:(SEL)selector;
- (void)forwardInvocation:(NSInvocation *)invocation;
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector;
+ (NSMethodSignature *)instanceMethodSignatureForSelector:(SEL)selector;
@end
#endif
#endif
