#import <objc/runtime.h>
#import <objc/message.h>
#import <objc/objc-sync.h>
#import <objc/NSObject.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct objc_method_description) == 16, "selector and type encoding");
_Static_assert(sizeof(objc_property_attribute_t) == 16, "attribute name and value");

static long increment(id self, SEL command, long value) {
    return self && sel_isEqual(command, sel_registerName("increment:")) ? value + 1 : -1;
}

static int inspect_protocol(Protocol *protocol, SEL selector) {
    struct objc_method_description description = protocol_getMethodDescription(protocol, selector, YES, YES);
    if (!sel_isEqual(description.name, selector) || !description.types || strcmp(description.types, "q@:q")) return 1;
    description = protocol_getMethodDescription(protocol, selector, NO, YES);
    if (description.name || description.types) return 2;
    unsigned count = 0;
    struct objc_method_description *methods = protocol_copyMethodDescriptionList(protocol, YES, YES, &count);
    if (!methods || count != 1 || !sel_isEqual(methods[0].name, selector) || methods[count].name) return 3;
    free(methods);
    return 0;
}

int main(void) {
    @autoreleasepool {
        SEL selector = sel_registerName("increment:");
        Protocol *protocol = objc_allocateProtocol("AlchemySDKCounter");
        if (!protocol || !sel_isMapped(selector)) return 4;
        protocol_addMethodDescription(protocol, selector, "q@:q", YES, YES);
        objc_registerProtocol(protocol);
        if (!protocol_isEqual(protocol, objc_getProtocol("AlchemySDKCounter"))) return 5;
        int status = inspect_protocol(protocol, selector);
        if (status) return status;

        Class cls = objc_allocateClassPair([NSObject class], "AlchemySDKCounterImpl", 0);
        if (!cls || !class_addIvar(cls, "_count", sizeof(long), 3, @encode(long)) ||
            !class_addMethod(cls, selector, (IMP)increment, "q@:q") || !class_addProtocol(cls, protocol)) return 6;
        const objc_property_attribute_t attrs[] = {{"T", @encode(long)}, {"N", ""}, {"V", "_count"}};
        if (!class_addProperty(cls, "count", attrs, 3) || class_addProperty(cls, "count", attrs, 3)) return 7;
        objc_registerClassPair(cls);
        class_setVersion(cls, 7);
        if (class_getVersion(cls) != 7 || !class_conformsToProtocol(cls, protocol) ||
            class_addIvar(cls, "_late", 1, 0, "c")) return 8;
        unsigned count = 0;
        Protocol **adopted = class_copyProtocolList(cls, &count);
        if (!adopted || count != 1 || !protocol_isEqual(adopted[0], protocol) || adopted[1]) return 9;
        free(adopted);
        objc_property_t prop = class_getProperty(cls, "count");
        char *backing = property_copyAttributeValue(prop, "V");
        objc_property_attribute_t *list = property_copyAttributeList(prop, &count);
        if (!backing || strcmp(backing, "_count") || count != 3 || !list ||
            strcmp(list[0].name, "T") || strcmp(list[0].value, @encode(long))) return 10;
        free(backing);
        free(list);

        Class clone = objc_duplicateClass(cls, "AlchemySDKCounterCopy", 0);
        if (!clone || class_getProperty(clone, "count") != prop ||
            class_getInstanceVariable(clone, "_count") != class_getInstanceVariable(cls, "_count")) return 14;
        objc_disposeClassPair(clone);
        if (strcmp(property_getName(prop), "count")) return 15;

        Method method = class_getInstanceMethod(cls, selector);
        char buffer[8] = {0};
        method_getArgumentType(method, 2, buffer, sizeof buffer);
        char *result = method_copyReturnType(method);
        if (!result || strcmp(result, "q") || strcmp(buffer, "q") || method_copyArgumentType(method, 3)) return 11;
        free(result);
        id object = [[cls alloc] init];
        if (objc_sync_enter(object) != OBJC_SYNC_SUCCESS || objc_sync_enter(object) != OBJC_SYNC_SUCCESS ||
            objc_sync_exit(object) != OBJC_SYNC_SUCCESS || objc_sync_exit(object) != OBJC_SYNC_SUCCESS ||
            objc_sync_exit(object) != OBJC_SYNC_NOT_OWNING_THREAD_ERROR) return 13;
        long value = ((long (*)(id, SEL, long))objc_msgSend)(object, selector, 41);
        [object release];
        if (value != 42) return 12;
        objc_disposeClassPair(cls);
    }
    puts("SDK Objective-C runtime passed");
    return 0;
}
