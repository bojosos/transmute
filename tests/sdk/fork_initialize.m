#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

// Fork before the send that triggered +initialize has dispatched. Both
// processes must resume it with its integer, vector and stack arguments.
static int child, callback, started, completed, inherited, nested;
static Method saved;

__attribute__((objc_root_class))
@interface Root
+ (id)identity;
+ (int)check:(int)a b:(double)b c:(int)c d:(int)d e:(int)e f:(int)f g:(int)g h:(int)h;
@end
@interface Inherited : Root
@end
@implementation Inherited
@end
@interface Nested : Root
@end
@implementation Nested
+ (void)initialize { ++nested; }
@end

static id keep(id receiver, SEL name) {
    (void)name;
    return receiver;
}

static void after_fork(void) {
    if (started != 1 || completed || callback || [Root identity] != objc_getClass("Root")) _exit(10);
    ++callback;
}

@implementation Root
+ (id)identity { return self; }
+ (void)initialize {
    if (self != [Root identity]) {
        ++inherited;
        return;
    }
    if (++started != 1) _exit(11);
    SEL selector = sel_registerName("retain");
    if (!class_addMethod(self, selector, (IMP)keep, "")) _exit(12);
    saved = class_getInstanceMethod(self, selector);
    if (!saved) _exit(13);
    pid_t pid = fork();
    if (pid < 0) { perror("fork in +initialize"); _exit(14); }
    if (!pid) {
        child = 1;
        if (callback != 1 || [Inherited identity] != objc_getClass("Inherited") ||
            [Nested identity] != objc_getClass("Nested") || inherited != 1 || nested != 1) _exit(15);
    } else {
        int status = 0;
        if (waitpid(pid, &status, 0) != pid || status) {
            fprintf(stderr, "initializer child status %d\n", status);
            _exit(16);
        }
        if (callback || inherited || nested) _exit(17);
    }
    if (class_getInstanceMethod(self, selector) != saved || method_getImplementation(saved) != (IMP)keep) _exit(18);
    ++completed;
}
+ (int)check:(int)a b:(double)b c:(int)c d:(int)d e:(int)e f:(int)f g:(int)g h:(int)h {
    return self == objc_getClass("Root") && started == 1 && completed == 1 &&
        a == 2 && b == 3.25 && c == 5 && d == 7 && e == 11 && f == 13 && g == 17 && h == 19;
}
@end

int main(void) {
    if (pthread_atfork(NULL, NULL, after_fork)) return 1;
    if (![Root check:2 b:3.25 c:5 d:7 e:11 f:13 g:17 h:19]) return 2;
    if ([Root identity] != objc_getClass("Root") || started != 1 || completed != 1) return 3;
    if (child) {
        if ([Inherited identity] != objc_getClass("Inherited") || [Nested identity] != objc_getClass("Nested") ||
            inherited != 1 || nested != 1 || callback != 1) _exit(19);
        _exit(0);
    }
    puts("SDK Objective-C initializer fork passed");
    return 0;
}
