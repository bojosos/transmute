// MIT-licensed, project-authored Alchemy fixture: Objective-C exceptions are
// C++ ABI exceptions. @throw unwinds through guest frames to the matching
// @catch (by class, then id), @finally runs on both paths, a bare @throw
// rethrows, and a thrown object is released once its handler finishes.
#include <objc/NSObject.h>
#include <objc/objc-exception.h>
#include <objc/runtime.h>
#include <stdio.h>
@interface Thrown : NSObject
@end
@implementation Thrown
@end
@interface Other : NSObject
@end
@implementation Other
@end
@interface Subclass : Thrown
@end
@implementation Subclass
@end

static int finally_runs;
static Thrown *kept;
static int initializations, subclass_initializations, intercepted;
@interface RaisingInitializer : NSObject
+ (int)probe;
@end
@implementation RaisingInitializer
+ (void)initialize {
    ++initializations;
    @throw kept;
}
+ (int)probe { return 73; }
@end
@interface AfterInitializer : RaisingInitializer
@end
@implementation AfterInitializer
+ (void)initialize { ++subclass_initializations; }
@end

static unsigned notifications;
static void observe_unwind(id unused, void *context) {
    notifications = 10 * notifications + (unused ? 9 : (unsigned)(uintptr_t)context);
}

@interface RaisingResolver : NSObject
@end
@interface RaisingResolver (Unimplemented)
+ (void)missingClassMethod;
- (void)missingInstanceMethod;
@end
@implementation RaisingResolver
+ (BOOL)resolveClassMethod:(SEL)sel {
    if (sel == @selector(missingClassMethod)) {
        objc_addExceptionHandler(observe_unwind, (void *)1);
        uintptr_t removed = objc_addExceptionHandler(observe_unwind, (void *)9);
        objc_addExceptionHandler(observe_unwind, (void *)2);
        objc_removeExceptionHandler(removed);
        @throw kept;
    }
    return NO;
}
+ (BOOL)resolveInstanceMethod:(SEL)sel {
    if (sel == @selector(missingInstanceMethod)) @throw kept;
    return NO;
}
@end
static objc_exception_preprocessor previous;
static id original;
static id replace_exception(id value) {
    ++intercepted;
    return previous(value) == original ? kept : value;
}

__attribute__((noinline)) static int thrower(int depth) {
    if (depth == 0) @throw kept;
    return thrower(depth - 1) + 1;
}

__attribute__((noinline)) static int guarded(void) {
    int result = 0;
    @try {
        result = thrower(3);
    } @finally {
        ++finally_runs;   // runs while the exception passes through
    }
    return result;
}

int main(void) {
    int caught = 0;
    kept = [Thrown new];
    @try {
        guarded();
    } @catch (Other *other) {
        return 1;
    } @catch (Thrown *thrown) {
        if (thrown != kept || ![thrown isKindOfClass:[Thrown class]]) return 2;
        caught += 1;
    } @finally {
        ++finally_runs;
    }
    @try {
        @throw [Other new];
    } @catch (id any) {
        caught += 10;
    }
    @try {
        @try {
            @throw [Subclass new];
        } @catch (Thrown *thrown) {
            @throw;   // rethrows the same exception
        }
    } @catch (Subclass *again) {
        caught += 100;
    }
    @try {
        caught += 1000;
    } @finally {
        ++finally_runs;   // no exception: the normal path
    }
    // The preprocessor chooses both the object and the class seen by @catch.
    original = [Other new];
    previous = objc_setExceptionPreprocessor(replace_exception);
    if (!previous) return 4;
    @try {
        objc_exception_throw(original);
    } @catch (Thrown *substitute) {
        if (substitute != kept) return 5;
    } @catch (id unexpected) {
        return 6;
    }
    // The provider calls +initialize on the guest's behalf. Only the
    // original throw should run the preprocessor, even across that boundary.
    intercepted = 0;
    @try {
        (void)[RaisingInitializer probe];
        return 8;
    } @catch (Thrown *value) {
        if (value != kept || intercepted != 1) return 9;
    } @catch (...) {
        return 10;
    }
    if ([RaisingInitializer probe] != 73 || [AfterInitializer probe] != 73 ||
        initializations != 1 || subclass_initializations != 1 || intercepted != 1) return 11;
    @try {
        objc_addExceptionHandler(observe_unwind, (void *)3);
        [RaisingResolver missingClassMethod];
        return 12;
    } @catch (Thrown *value) {
        if (value != kept || intercepted != 2 || notifications != 123) return 13;
    }
    // Reflection enters the runtime directly, without objc_msgSend's frame.
    @try {
        (void)class_getInstanceMethod([RaisingResolver class], @selector(missingInstanceMethod));
        return 14;
    } @catch (Thrown *value) {
        if (value != kept || intercepted != 3) return 15;
    }
    if (objc_setExceptionPreprocessor(previous) != replace_exception) return 7;
    // Both @try regions can share a frame. Catching inside the nested
    // region must leave the outer registration live and removable.
    @try {
        uintptr_t outer = objc_addExceptionHandler(observe_unwind, (void *)9);
        @try {
            objc_addExceptionHandler(observe_unwind, (void *)4);
            @throw kept;
        } @catch (Thrown *value) {
            if (value != kept || notifications != 1234) return 16;
        }
        objc_removeExceptionHandler(outer);
    } @catch (...) {
        return 17;
    }
    [original release];
    // Every handler has finished: the exceptions no longer hold their objects.
    if ([kept retainCount] != 1) return 3;
    printf("Objective-C exceptions: %d %d\n", caught, finally_runs);
    return 0;
}
