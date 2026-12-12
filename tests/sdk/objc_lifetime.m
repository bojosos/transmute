#import <objc/NSObject.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int weakNotices, destroyed, cleared, lookups;
static id weakSlot;
static char key;
static BOOL denyStore, denyLoad;
static unsigned zoneAllocations;

static id allocateInZone(Class cls, SEL selector, struct _NSZone *zone) {
    if (selector != @selector(allocWithZone:) || zone) return nil;
    ++zoneAllocations;
    return class_createInstance(cls, 0);
}

@interface TrackedOwner : NSObject @end
@implementation TrackedOwner
- (oneway void)release { [super release]; }
- (BOOL)allowsWeakReference { return !denyStore; }
- (BOOL)retainWeakReference {
    if (denyLoad) return NO;
    [self retain];
    return YES;
}
- (void)_setWeaklyReferenced { if (weakSlot == self) ++weakNotices; }
- (void)dealloc {
    ++destroyed;
    [super dealloc];
    if (!weakSlot) ++cleared;
}
@end

static objc_hook_getClass previous;
static BOOL findClass(const char *name, Class *out) {
    ++lookups;
    if (lookups > 2) return NO;
    if (!strcmp(name, "AliasForOwner")) {
        *out = objc_getClass("NestedAlias");
        return *out != Nil;
    }
    if (!strcmp(name, "NestedAlias")) {
        char sameName[] = "AliasForOwner";
        if (objc_lookUpClass(sameName)) return NO;
        *out = [TrackedOwner class];
        return YES;
    }
    return previous(name, out);
}

int main(int argc, char **argv) {
    if (!argc) return 1;
    const char *path = class_getImageName([TrackedOwner class]);
    if (!path || strcmp(path, argv[0])) return 2;
    unsigned count = 0;
    Class *classes = objc_copyClassesForImage(path, &count);
    if (!classes || count != 1 || classes[0] != [TrackedOwner class] || classes[count]) return 3;
    free(classes);

    objc_setHook_getClass(findClass, &previous);
    Class alias = objc_getClass("AliasForOwner");
    objc_setHook_getClass(previous, NULL);
    if (alias != [TrackedOwner class] || lookups != 2 || objc_getClass("AliasForOwner")) return 4;

    id owner = [NSObject new];
    if (object_setClass(owner, alias) != [NSObject class]) return 5;
    denyStore = YES;
    if (objc_initWeakOrNil(&weakSlot, owner) || weakSlot || weakNotices) return 12;
    denyStore = NO;
    objc_storeWeak(&weakSlot, owner);
    if (weakNotices != 1) return 6;
    denyLoad = YES;
    if (objc_loadWeakRetained(&weakSlot) || weakSlot != owner || [owner retainCount] != 1) return 13;
    denyLoad = NO;
    id loaded = objc_loadWeakRetained(&weakSlot);
    if (loaded != owner || [owner retainCount] != 2) return 14;
    [loaded release];
    objc_destroyWeak(&weakSlot);
    if (weakSlot != owner) return 7;
    objc_initWeak(&weakSlot, owner);
    if (weakNotices != 2) return 8;
    id value = [NSObject new], weakValue;
    objc_initWeak(&weakValue, value);
    objc_setAssociatedObject(owner, &key, value, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [value release];
    if (!weakValue || objc_getAssociatedObject(owner, &key) != weakValue) return 9;
    [owner release];
    if (weakValue || weakSlot || destroyed != 1 || cleared != 1) return 10;
    objc_destroyWeak(&weakSlot);
    objc_destroyWeak(&weakValue);

    Class cls = objc_allocateClassPair([NSObject class], "LifetimeTest", 0);
    objc_registerClassPair(cls);
    Class meta = object_getClass(cls);
    Method classRetain = class_getClassMethod(cls, @selector(retain));
    Method instanceRetain = class_getInstanceMethod(cls, @selector(retain));
    if (!classRetain || !instanceRetain || classRetain == instanceRetain) return 15;
    id plain = [cls new];
    if (!plain || object_getClass(plain) != cls) return 16;
    [plain release];
    if (!class_addMethod(meta, @selector(allocWithZone:), (IMP)allocateInZone, "@@:^v")) return 17;
    id custom = [cls new];
    if (!custom || object_getClass(custom) != cls || zoneAllocations != 1) return 18;
    [custom release];
    objc_setAssociatedObject(cls, &key, [NSObject class], OBJC_ASSOCIATION_ASSIGN);
    objc_setAssociatedObject(meta, &key, [NSObject class], OBJC_ASSOCIATION_ASSIGN);
    objc_disposeClassPair(cls);
    if (objc_getAssociatedObject(cls, &key) || objc_getAssociatedObject(meta, &key)) return 11;
    puts("SDK Objective-C lifetime passed");
    return 0;
}
