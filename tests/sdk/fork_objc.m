#include <errno.h>
#include <objc/objc-sync.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern void _objc_flush_caches(Class);

static int loads, initializations, first_uses, child_checks;
static Class saved_class;
static SEL saved_selector;
static Ivar saved_ivar;
static const char *saved_image;
static Method saved_method;
static const char *saved_types;

__attribute__((objc_root_class))
@interface ForkWarm {
    Class isa;
    int number;
}
+ (int)warm;
+ (int)cold;
@end
@implementation ForkWarm
+ (void)load { ++loads; }
+ (void)initialize { ++initializations; }
+ (int)warm { return 73; }
+ (int)cold { return 74; }
@end

@interface ForkWarm (Added)
+ (int)additional:(int)value;
@end

static int additional(id receiver, SEL name, int value) {
    return receiver == (id)saved_class && name == @selector(additional:) ? value + 42 : -1;
}

static int check_added_method(void) {
    Method method = class_getClassMethod(saved_class, @selector(additional:));
    return method && method == saved_method && method_getImplementation(method) == (IMP)additional &&
        saved_types && method_getTypeEncoding(method) == saved_types && !strcmp(saved_types, "i@:i") &&
        [ForkWarm additional:31] == 73;
}

__attribute__((objc_root_class))
@interface ForkCold
+ (int)first;
@end
@implementation ForkCold
+ (void)initialize { ++first_uses; }
+ (int)first { return first_uses; }
@end

static void check_child(void) {
    if (objc_getClass("ForkWarm") != saved_class || sel_registerName("warm") != saved_selector) _exit(10);
    if (class_getInstanceVariable(saved_class, "number") != saved_ivar ||
        ivar_getOffset(saved_ivar) != sizeof(Class) || class_getImageName(saved_class) != saved_image ||
        !*saved_image) _exit(16);
    if ([ForkWarm warm] != 73 || [ForkWarm cold] != 74 || loads != 1 || initializations != 1) _exit(11);
    if (!check_added_method()) _exit(17);
    if (first_uses || [ForkCold first] != 1 || [ForkCold first] != 1) _exit(12);
    // Darwin resets ordinary synchronized monitors in the child, including
    // recursive locks held by the thread that called fork.
    if (!objc_sync_try_enter(saved_class) || objc_sync_exit(saved_class) ||
        objc_sync_exit(saved_class) != OBJC_SYNC_NOT_OWNING_THREAD_ERROR) _exit(13);
    ++child_checks;
}

int main(void) {
    saved_class = objc_getClass("ForkWarm");
    saved_selector = @selector(warm);
    saved_ivar = class_getInstanceVariable(saved_class, "number");
    saved_image = class_getImageName(saved_class);
    if (!saved_ivar || ivar_getOffset(saved_ivar) != sizeof(Class) || !saved_image || !*saved_image) return 16;
    if (!saved_class || [ForkWarm warm] != 73 || [ForkWarm warm] != 73 ||
        loads != 1 || initializations != 1 || first_uses) return 1;
    if (!class_addMethod(object_getClass(saved_class), @selector(additional:), (IMP)additional, "i@:i")) return 18;
    saved_method = class_getClassMethod(saved_class, @selector(additional:));
    saved_types = method_getTypeEncoding(saved_method);
    if (!check_added_method()) return 19;
    if (pthread_atfork(NULL, NULL, check_child)) return 2;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (attempt) _objc_flush_caches((Class)0);
        if (objc_sync_enter(saved_class) || objc_sync_enter(saved_class)) return 3;
        pid_t pid = fork();
        if (!pid) _exit(child_checks == 1 && [ForkWarm warm] == 73 ? 0 : 14);
        if (pid < 0) { perror("fork"); return 4; }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid || status) {
            fprintf(stderr, "Objective-C fork child status %d\n", status);
            return 5;
        }
        if (objc_sync_exit(saved_class) || objc_sync_exit(saved_class) ||
            objc_sync_exit(saved_class) != OBJC_SYNC_NOT_OWNING_THREAD_ERROR) return 6;
        if (child_checks || first_uses || loads != 1 || initializations != 1 || [ForkWarm warm] != 73) return 7;
        if (!check_added_method()) return 20;
    }
    // A runtime-created class cannot be reconstructed by mapping the executable.
    Class dynamic = objc_allocateClassPair(saved_class, "ForkDynamic", 0);
    if (!dynamic) return 8;
    objc_registerClassPair(dynamic);
    errno = 0;
    pid_t pid = fork();
    if (!pid) _exit(15);
    if (pid > 0) (void)waitpid(pid, NULL, 0);
    if (pid != -1 || errno != ENOTSUP) return 9;
    puts("SDK Objective-C fork passed");
    return 0;
}
