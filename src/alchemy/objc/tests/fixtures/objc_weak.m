// MIT-licensed, project-authored Alchemy fixture (owner: A1): ARC weak
// references (objc_initWeak, objc_loadWeakRetained, objc_copyWeak,
// objc_destroyWeak) are cleared by deallocation, and ARC block retains
// (objc_retainBlock) copy blocks to the heap.
#include "alchemy_objc_fixture.h"
static int destroyed;
@interface Tracked : NSObject
@end
@implementation Tracked
- (void)dealloc { ++destroyed; }
@end
typedef long (^Getter)(void);
static Getter make_getter(long seed) { return ^long(void) { return seed + 1; }; }
static Getter keep;
typedef struct objc_ivar *Ivar;
extern Ivar class_getInstanceVariable(Class, const char *);
extern const unsigned char *class_getIvarLayout(Class);
extern const unsigned char *class_getWeakIvarLayout(Class);
extern void object_setIvar(id, Ivar, id);
extern void object_setIvarWithStrongDefault(id, Ivar, id);
extern id object_getIvar(id, Ivar);
extern id objc_loadWeak(__weak id *);
// object_copy returns an owned instance, normally consumed by a non-ARC caller.
extern id object_copy(id, unsigned long) __attribute__((ns_returns_retained));

@interface References : NSObject {
@public
    long number;
    id owned;
    __weak id observer;
    __unsafe_unretained id borrowed;
}
@end
@implementation References @end
@interface MoreReferences : References { @public id other; }
@end
@implementation MoreReferences @end

static int reflect(void) {
    const unsigned char *strong = class_getIvarLayout([References class]);
    const unsigned char *weak = class_getWeakIvarLayout([References class]);
    if (!strong || !weak || *strong != 0x11 || *weak != 0x21) return 3;
    Class cls = [MoreReferences class];
    Ivar owned = class_getInstanceVariable(cls, "owned");
    Ivar observer = class_getInstanceVariable(cls, "observer");
    Ivar borrowed = class_getInstanceVariable(cls, "borrowed");
    if (!owned || !observer || !borrowed) return 4;
    MoreReferences *box = [MoreReferences new];
    box->number = 123;
    __weak id witness;
    @autoreleasepool {
        id value = [NSObject new];
        witness = value;
        object_setIvar(box, owned, value);
        object_setIvarWithStrongDefault(box, observer, value);
        object_setIvarWithStrongDefault(box, borrowed, value);
        if (box->borrowed != value || object_getIvar(box, observer) != value) return 5;
        if (CFGetRetainCount((__bridge CFTypeRef)value) != 2) return 8;
        if (objc_loadWeak(&box->observer) != value) return 9;
        if (CFGetRetainCount((__bridge CFTypeRef)value) != 2) return 10;
    }
    MoreReferences *copy = object_copy(box, 0);
    object_setIvar(box, owned, nil);
    @autoreleasepool {
        if (!witness || copy->owned != witness || copy->observer != witness || copy->number != 123) return 6;
    }
    object_setIvar(copy, owned, nil);
    if (witness || box->observer || copy->observer) return 7;
    return 0;
}
static int exercise(long *loaded) {
    __weak id weak;
    @autoreleasepool {
        id strong = [[Tracked alloc] init];
        weak = strong;
        __weak id copied = weak;
        if (weak != strong || copied != strong) return 1;
        *loaded = weak == strong ? 1 : 0;
        keep = make_getter(41);
        strong = nil;
    }
    if (destroyed != 1 || weak != nil) return 2;
    return 0;
}
int main(void) {
    const int reflection = reflect();
    if (reflection) return reflection;
    long loaded = 0;
    const int result = exercise(&loaded);
    if (result) return result;
    printf("Objective-C weak: %ld %ld %d\n", keep(), loaded, destroyed);
    return 0;
}
