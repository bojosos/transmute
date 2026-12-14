#import <objc/runtime.h>
#import <objc/objc-abi.h>
#import <objc/objc-exception.h>
#import <objc/objc-gdb.h>
#import <objc/message.h>
#import <objc/objc-sync.h>
#import <objc/NSObject.h>
#include <Block_private.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct objc_method_description) == 16, "selector and type encoding");
_Static_assert(sizeof(objc_property_attribute_t) == 16, "attribute name and value");

extern id objc_retainAutoreleaseReturnValue(id);
extern id objc_autoreleaseReturnValue(id);
extern const char *_protocol_getMethodTypeEncoding(Protocol *, SEL, BOOL, BOOL);
static int released, initialized;

static id preprocess(id value) { return value; }
static int matches(Class cls, id value) { return [value isKindOfClass:cls]; }
static void uncaught(id value) { (void)value; }

static int inspect_blocks(id receiver, int increment) {
    int (^answer)(id, int) = Block_copy(^(id object, int value) {
        return object == receiver ? value + increment : 0;
    });
    if (!answer || !_Block_has_signature(answer) || _Block_use_stret(answer) ||
        !_Block_signature(answer) || Block_size(answer) < 32) return 74;
    IMP imp = imp_implementationWithBlock((id)answer);
    if (!imp || imp_getBlock(imp) != (id)answer) return 75;
    Block_release(answer);
    if (((int (*)(id, SEL, int))imp)(receiver, sel_registerName("answer:"), 41) != 42 ||
        !imp_removeBlock(imp) || imp_getBlock(imp) || imp_removeBlock(imp)) return 76;

    // The seventh integer arrives on the stack, scale in d0, and the
    // 24-byte result via the caller's indirect result pointer in x8.
    typedef struct { long sum, last; double scale; } Mixed;
    typedef Mixed (*MixedMethod)(id, SEL, long, long, long, long, long, long, long, double);
    IMP wide = imp_implementationWithBlock((id)^Mixed(id object, long a, long b, long c, long d,
                                                     long e, long f, long g, double scale) {
        return (Mixed){object == receiver ? a + b + c + d + e + f + g : 0, g + increment, scale * 2};
    });
    if (!wide || imp_getBlock(imp)) return 77;
    Mixed result = ((MixedMethod)wide)(receiver, NULL, 1, 2, 3, 4, 5, 6, 7, 0.25);
    if (result.sum != 28 || result.last != 8 || result.scale != 0.5 || !imp_removeBlock(wide)) return 78;
    IMP floating = imp_implementationWithBlock((id)^double(id object, double n) {
        return object == receiver ? n + increment : 0;
    });
    if (!floating || ((double (*)(id, SEL, double))floating)(receiver, NULL, 1.5) != 2.5 ||
        !imp_removeBlock(floating)) return 79;
    return 0;
}

static int inspect_exception_hooks(id value) {
    objc_exception_preprocessor prior = objc_setExceptionPreprocessor(preprocess);
    if (!prior || prior(value) != value || objc_setExceptionPreprocessor(prior) != preprocess) return 71;
    objc_exception_matcher matcher = objc_setExceptionMatcher(matches);
    Class other = objc_getClass("FirstMessage");
    if (!other || !matcher || !matcher([NSObject class], value) || matcher(other, value) ||
        objc_setExceptionMatcher(matcher) != matches) return 72;
    objc_uncaught_exception_handler handler = objc_setUncaughtExceptionHandler(uncaught);
    if (objc_setUncaughtExceptionHandler(handler) != uncaught) return 73;
    return 0;
}

@interface LoadTemporary : NSObject @end
@implementation LoadTemporary
+ (void)load { [[self new] autorelease]; }
- (void)dealloc {
    if (++released == 1) [[LoadTemporary new] autorelease];
    [super dealloc];
}
@end

@interface FirstMessage : NSObject @end
@implementation FirstMessage
+ (void)initialize {
    ++initialized;
    [[LoadTemporary new] autorelease];
}
@end
@interface RawObject : FirstMessage @end
@implementation RawObject @end
@interface LookupObject : FirstMessage @end
@implementation LookupObject @end

static int inspect_realized_classes(void) {
    NXMapTable *table = gdb_objc_realized_classes;
    const char name[] = "AlchemyDebuggerProbe";
    Class owner = objc_getClass("FirstMessage");
    if (!table || table->prototype != &NXStrValueMapPrototype || !table->buckets ||
        (objc_debug_class_rw_data_mask & 7) || strcmp(objc_debug_class_getNameRaw(owner), "FirstMessage")) return 51;
    // Installing provider methods must leave unused classes pending. The
    // guest's first lookup publishes the class exactly once.
    void *foundation = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_LAZY);
    if (!foundation || NXMapGet(table, "NSFileManager")) return 63;
    uintptr_t before = objc_debug_realized_class_generation_count;
    Class manager = objc_getClass("NSFileManager");
    if (!manager || NXMapGet(table, "NSFileManager") != manager ||
        objc_debug_realized_class_generation_count <= before) return 64;
    before = objc_debug_realized_class_generation_count;
    if (objc_getClass("NSFileManager") != manager || objc_debug_realized_class_generation_count != before ||
        dlclose(foundation)) return 65;
    unsigned original = NXCountMapTable(table);
    uintptr_t generation = objc_debug_realized_class_generation_count;
    Class pending = objc_allocateClassPair(owner, name, 0);
    if (!pending || NXMapGet(table, name) || objc_debug_realized_class_generation_count <= generation) return 52;
    generation = objc_debug_realized_class_generation_count;
    objc_registerClassPair(pending);
    if (objc_debug_realized_class_generation_count != generation || NXCountMapTable(table) != original + 1 ||
        NXMapGet(table, name) != pending || table->count != original + 1) return 53;
    void *mapped = NULL;
    const char *key = NXMapMember(table, name, &mapped);
    if (key == NX_MAPNOTAKEY || mapped != pending || strcmp(key, name) ||
        !table->prototype->isEqual(table, key, name) || table->prototype->hash(table, key) != table->prototype->hash(table, name)) return 54;
    NXMapState cursor = NXInitMapState(table);
    const void *k = NULL, *v = NULL;
    unsigned entries = 0, found = 0;
    while (NXNextMapState(table, &cursor, &k, &v)) {
        if (++entries > table->count) return 55;
        if (v == pending && !strcmp(k, name)) ++found;
    }
    if (entries != table->count || found != 1) return 56;
    unsigned count = 0;
    Class *classes = objc_copyRealizedClassList(&count);
    if (!classes || !count || classes[count]) return 57;
    found = 0;
    for (unsigned i = 0; i < count; ++i) found += classes[i] == pending;
    free(classes);
    objc_disposeClassPair(pending);
    if (found != 1 || initialized || NXMapGet(table, name) || NXCountMapTable(table) != original ||
        objc_debug_realized_class_generation_count <= generation || NXMapMember(table, name, &mapped) != NX_MAPNOTAKEY) return 58;
    return 0;
}

static int inspect_initialization(void) {
    if (released != 2 || initialized) return 16;
    Class owner = objc_getClass("FirstMessage");
    if (!class_getInstanceSize(owner) || initialized) return 17;
    if (objc_retainAutoreleaseReturnValue(owner) != owner || initialized != 1 || released != 3) return 18;
    @autoreleasepool {
        id raw = class_createInstance(objc_getClass("RawObject"), 0);
        if (!raw || initialized != 1 || objc_autoreleaseReturnValue(raw) != raw || initialized != 2) return 19;
        if (released != 4) return 20;
    }
    Class meta = object_getClass(objc_getClass("LookupObject"));
    if (initialized != 2 || !class_getMethodImplementation(meta, @selector(class)) || initialized != 3) return 21;
    if (!class_getMethodImplementation(meta, @selector(class)) || initialized != 3 || released != 5) return 22;
    return 0;
}

static long increment(id self, SEL command, long value) {
    return self && sel_isEqual(command, sel_registerName("increment:")) ? value + 1 : -1;
}

static int inspect_class_identity(void) {
    Class owner = [FirstMessage class], replacement = [RawObject class];
    id original = class_createInstanceFromZone(owner, 12, NULL);
    if (!original || class_createInstanceFromZone(Nil, 0, NULL)) return 66;
    unsigned char *tail = object_getIndexedIvars(original);
    memset(tail, 0x5a, 12);
    id duplicate = object_copyFromZone(original, 12, NULL);
    if (!duplicate || duplicate == original || object_getClass(duplicate) != owner ||
        memcmp(object_getIndexedIvars(duplicate), tail, 12) || object_copyFromZone(nil, 0, NULL)) return 67;
    tail[11] = 0;
    if (((unsigned char *)object_getIndexedIvars(duplicate))[11] != 0x5a) return 68;
    [original release];
    [duplicate release];
    id instance = class_createInstance(owner, 0);
    if (!instance || class_getInstanceSize(owner) != class_getInstanceSize(replacement)) return 34;
    // Guest runtimes may write a compatible isa word before asking libobjc
    // for the previous class, or clear a recycled instance before restoring it.
    memcpy((void *)instance, &replacement, sizeof replacement);
    if (object_getClass(instance) != replacement || strcmp(object_getClassName(instance), "RawObject")) return 35;
    if (object_setClass(instance, owner) != replacement || object_getClass(instance) != owner) return 36;
    memset((void *)instance, 0, sizeof(Class));
    if (object_setClass(instance, owner) != Nil || object_getClass(instance) != owner) return 37;
    [instance release];
    const char *noObject = object_getClassName(nil), *noClass = class_getName(Nil);
    if (!noObject || !noClass || strcmp(noObject, "nil") || strcmp(noClass, "nil")) return 38;
    return 0;
}

@protocol TypedFactory
- (FirstMessage *)makeFirst;
- (RawObject *)makeRaw;
@optional
+ (LookupObject *)lookup;
@end

__attribute__((objc_runtime_name("_TtP7Alchemy6Reader_")))
@protocol ImportedReader
@end

static int inspect_names(void) {
    Protocol *reader = @protocol(ImportedReader);
    if (!reader || objc_getProtocol("Alchemy.Reader") != reader || objc_getProtocol("_TtP7Alchemy6Reader_") != reader ||
        strcmp(protocol_getName(reader), "Alchemy.Reader") || objc_allocateProtocol("Alchemy.Reader")) return 26;
    unsigned count = 0, matches = 0;
    Protocol **all = objc_copyProtocolList(&count);
    if (!all) return 27;
    for (unsigned i = 0; i < count; ++i) matches += all[i] == reader;
    free(all);
    if (matches != 1) return 28;

    Protocol *pending = objc_allocateProtocol("_TtP4Data5Store_");
    if (!pending || objc_allocateProtocol("Data.Store") || objc_getProtocol("Data.Store")) return 29;
    objc_registerProtocol(pending);
    if (objc_getProtocol("Data.Store") != pending || strcmp(protocol_getName(pending), "Data.Store")) return 30;
    const char *malformed = "_TtP999999999999999999999Data5Store_";
    Protocol *literal = objc_allocateProtocol(malformed);
    if (!literal || strcmp(protocol_getName(literal), malformed)) return 31;
    objc_registerProtocol(literal);
    return 0;
}

static int inspect_encodings(void) {
    // Reference the methods in a different order than their declarations.
    Protocol *proto = @protocol(TypedFactory);
    const char *lookup = _protocol_getMethodTypeEncoding(proto, @selector(lookup), NO, NO);
    const char *raw = _protocol_getMethodTypeEncoding(proto, @selector(makeRaw), YES, YES);
    const char *first = _protocol_getMethodTypeEncoding(proto, @selector(makeFirst), YES, YES);
    if (!lookup || !strstr(lookup, "LookupObject") || !raw || !strstr(raw, "RawObject") ||
        !first || !strstr(first, "FirstMessage")) return 24;
    struct objc_method_description plain = protocol_getMethodDescription(proto, @selector(makeRaw), YES, YES);
    if (!plain.types || plain.types[0] != '@' || strstr(plain.types, "RawObject")) return 25;
    return 0;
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

static int inspect_ivar_layouts(void) {
    Class owner = objc_allocateClassPair([NSObject class], "AlchemySDKReferences", 0);
    if (!owner || !class_addIvar(owner, "first", sizeof(id), 3, "@") ||
        !class_addIvar(owner, "second", sizeof(id), 3, "@")) return 39;
    unsigned char strong[] = {0x01, 0}, weak[] = {0x11, 0};
    class_setIvarLayout(owner, strong);
    class_setWeakIvarLayout(owner, weak);
    strong[0] = weak[0] = 0;
    objc_registerClassPair(owner);
    Class clone = objc_duplicateClass(owner, "AlchemySDKReferenceCopy", 0);
    if (!clone || !class_getIvarLayout(clone) || *class_getIvarLayout(clone) != 0x01 ||
        !class_getWeakIvarLayout(clone) || *class_getWeakIvarLayout(clone) != 0x11) return 40;
    id reference = [clone new], value = [NSObject new];
    Ivar first = object_setInstanceVariable(reference, "first", value);
    Ivar second = object_setInstanceVariableWithStrongDefault(reference, "second", value);
    if (!first || !second || [value retainCount] != 2) return 41;
    [value release];
    @autoreleasepool {
        void *read = NULL;
        if (object_getInstanceVariable(reference, "second", &read) != second ||
            read != object_getIvar(reference, first)) return 42;
    }
    object_setIvar(reference, first, nil);
    if (object_getIvar(reference, second)) return 43;
    [reference release];
    objc_disposeClassPair(clone);
    objc_disposeClassPair(owner);
    return 0;
}

@interface OwnedByGuest : NSObject {
@public
    unsigned long owners;
    unsigned checks;
}
@end
@implementation OwnedByGuest
- (unsigned long)retainCount { ++checks; return owners; }
@end

static int inspect_ownership(void) {
    if (objc_isUniquelyReferenced(nil) || objc_isUniquelyReferenced([NSObject class])) return 44;
    OwnedByGuest *item = [OwnedByGuest new];
    item->owners = 2;
    if (objc_isUniquelyReferenced(item) || item->checks != 1) return 45;
    item->owners = 1;
    if (!objc_isUniquelyReferenced(item) || item->checks != 2) return 46;
    [item release];

    NSObject *plain = [NSObject new];
    if (!objc_isUniquelyReferenced(plain)) return 47;
    [plain retain];
    if (objc_isUniquelyReferenced(plain)) return 48;
    [plain release];
    [plain release];
    return 0;
}

static int inspect_accessors(void) {
    Class owner = [RawObject class], replacement = [LookupObject class];
    id instance = [owner new];
    SEL selector = @selector(class);
    if (objc_getProperty(nil, selector, 0, YES) != nil ||
        objc_getProperty(owner, selector, 0, NO) != object_getClass(owner)) return 49;
    objc_setProperty(instance, selector, 0, replacement, YES, 0);
    if (objc_getProperty(instance, selector, 0, YES) != replacement ||
        object_setClass(instance, owner) != replacement) return 50;
    [instance release];
    return 0;
}

static void *synchronize_only(void *context) {
    id lock = (id)context;
    if (pthread_getspecific(40)) return context;
    if (objc_sync_enter(lock) || objc_sync_enter(lock) || objc_sync_exit(lock) || objc_sync_exit(lock))
        return context;
    return pthread_getspecific(40);
}

int main(void) {
    @autoreleasepool {
        int realized = inspect_realized_classes();
        if (realized) return realized;
        int first = inspect_initialization();
        if (first) return first;
        // objc4's first reserved key is needed by +initialize, whereas a
        // fresh pthread doing only recursive synchronization needs no data.
        NSObject *lock = [NSObject new];
        void *threadData = pthread_getspecific(40), *workerResult = NULL;
        pthread_t worker;
        if (!lock || !threadData || pthread_create(&worker, NULL, synchronize_only, (void *)lock)) return 61;
        if (pthread_join(worker, &workerResult) || workerResult || pthread_getspecific(40) != threadData) return 62;
        int hooks = inspect_exception_hooks(lock);
        if (hooks) return hooks;
        int blocks = inspect_blocks(lock, 1);
        if (blocks) return blocks;
        [lock release];
        int identity = inspect_class_identity();
        if (identity) return identity;
        int encodings = inspect_encodings();
        if (encodings) return encodings;
        int names = inspect_names();
        if (names) return names;
        int layouts = inspect_ivar_layouts();
        if (layouts) return layouts;
        int ownership = inspect_ownership();
        if (ownership) return ownership;
        int accessors = inspect_accessors();
        if (accessors) return accessors;
        SEL selector = sel_registerName("increment:");
        Protocol *pending = objc_allocateProtocol("AlchemySDKPending");
        Protocol *protocol = objc_allocateProtocol("AlchemySDKCounter");
        if (!pending || !protocol || !sel_isMapped(selector)) return 4;
        objc_registerProtocol(pending);
        protocol_addProtocol(protocol, pending);
        if (!protocol_conformsToProtocol(protocol, pending)) return 23;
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
        __block unsigned matches = 0;
        objc_enumerateClasses(OBJC_DYNAMIC_CLASSES, "AlchemySDKCounter", protocol, [NSObject class],
                              ^(Class candidate, BOOL *stop) {
            if (candidate == cls || candidate == clone) ++matches;
            *stop = YES;
        });
        if (matches != 1) return 32;
        objc_enumerateClasses(OBJC_DYNAMIC_CLASSES, "AlchemySDKCounter", protocol, [NSObject class],
                              ^(Class candidate, BOOL *stop) {
            if (!*stop && (candidate == cls || candidate == clone)) ++matches;
        });
        if (matches != 3) return 33;
        objc_disposeClassPair(clone);
        if (strcmp(property_getName(prop), "count")) return 15;

        Method method = class_getInstanceMethod(cls, selector);
        char buffer[8] = {0};
        method_getArgumentType(method, 2, buffer, sizeof buffer);
        char *result = method_copyReturnType(method);
        if (!result || strcmp(result, "q") || strcmp(buffer, "q") || method_copyArgumentType(method, 3)) return 11;
        free(result);
        id object = [[cls alloc] init];
        if (objc_sync_enter(object) != OBJC_SYNC_SUCCESS || !objc_sync_try_enter(object) ||
            objc_sync_exit(object) != OBJC_SYNC_SUCCESS || objc_sync_exit(object) != OBJC_SYNC_SUCCESS ||
            objc_sync_exit(object) != OBJC_SYNC_NOT_OWNING_THREAD_ERROR) return 13;
        long value = ((long (*)(id, SEL, long))objc_msgSend)(object, selector, 41);
        long direct = ((long (*)(id, Method, long))method_invoke)(object, method, 81);
        [object release];
        if (value != 42 || direct != 82) return 12;
        objc_disposeClassPair(cls);
    }
    puts("SDK Objective-C runtime passed");
    return 0;
}
