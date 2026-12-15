#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// Two peers remain inside +initialize across both forks. A discarded
// root's implementation must not run again, while a distinct subclass
// implementation is unsafe even though the child has no thread to wait on.
static _Atomic int root_ready, sub_ready, done;
static int report[2], base_calls, started, completed, child;
static Method retained;

static id keep(id receiver, SEL name) {
    (void)name;
    return receiver;
}

__attribute__((objc_root_class))
@interface SleepingRoot
+ (int)answer;
@end
@implementation SleepingRoot
+ (int)answer { return 7; }
+ (void)initialize {
    if (root_ready || [SleepingRoot answer] != 7) _exit(10);
    SEL selector = sel_registerName("retain");
    if (!class_addMethod(self, selector, (IMP)keep, "")) _exit(11);
    retained = class_getInstanceMethod(self, selector);
    root_ready = 1;
    while (!done) sleep(1);
}
@end
@interface Inherited : SleepingRoot @end
@implementation Inherited @end

__attribute__((objc_root_class))
@interface Base
+ (int)answer;
@end
@implementation Base
+ (void)initialize { ++base_calls; }
+ (int)answer { return 11; }
@end
@interface SleepingSub : Base @end
@implementation SleepingSub
+ (void)initialize {
    if (sub_ready || base_calls != 1) _exit(12);
    sub_ready = 1;
    while (!done) sleep(1);
}
@end

__attribute__((objc_root_class))
@interface Caller
+ (int)answer;
@end
@interface CallerChild : Caller @end
@implementation CallerChild @end
@implementation Caller
+ (int)answer { return 13; }
+ (void)initialize {
    if (++started != 1 || [Caller answer] != 13) _exit(13);
    for (int unsafe = 0; unsafe < 2; ++unsafe) {
        const pid_t pid = fork();
        if (pid < 0) { perror("fork in concurrent +initialize"); _exit(14); }
        if (!pid) {
            child = 1;
            if ([CallerChild answer] != 13 || [Inherited answer] != 7 || base_calls != 1 ||
                !retained || method_getImplementation(retained) != (IMP)keep) _exit(15);
            if (unsafe) {
                if (dup2(report[1], 2) != 2) _exit(16);
                [SleepingSub answer];
                _exit(17);
            }
            break;
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != unsafe) {
            fprintf(stderr, "initializer child %d status %d\n", unsafe, status);
            _exit(18);
        }
    }
    ++completed;
}
@end

static void *initialize(void *argument) {
    int answer = argument == &root_ready ? [SleepingRoot answer] : [SleepingSub answer];
    return answer == (argument == &root_ready ? 7 : 11) ? argument : NULL;
}

int main(void) {
    pthread_t root, sub;
    if (pipe(report) || pthread_create(&root, NULL, initialize, &root_ready) ||
        pthread_create(&sub, NULL, initialize, &sub_ready)) return 1;
    while (!root_ready || !sub_ready) pthread_yield_np();
    if ([Caller answer] != 13 || started != 1 || completed != 1) return 2;
    if (child) _exit([CallerChild answer] == 13 && [Inherited answer] == 7 ? 0 : 19);
    done = 1;
    void *result;
    if (pthread_join(root, &result) || result != &root_ready ||
        pthread_join(sub, &result) || result != &sub_ready || base_calls != 1) return 3;
    if (close(report[1])) return 4;
    char text[1024] = {0};
    size_t size = 0;
    while (size < sizeof text - 1) {
        ssize_t count = read(report[0], text + size, sizeof text - 1 - size);
        if (count < 0) return 5;
        if (!count) break;
        size += (size_t)count;
    }
    if (close(report[0]) || !strstr(text, "+[SleepingSub initialize]") ||
        !strstr(text, "objc_initializeAfterForkError") || !strstr(text, "HALTED\n")) {
        fprintf(stderr, "missing child halt diagnostic in '%s'\n", text);
        return 6;
    }
    puts("SDK Objective-C peer initializer fork passed");
    return 0;
}
