#include <pthread.h>
#include <pthread/introspection.h>
#include <pthread/introspection_private.h>
#include <pthread/private.h>
#include <pthread/qos.h>
#include <pthread/sched.h>
#include <sched.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(sizeof(pthread_attr_t) == 64 && sizeof(pthread_t) == 8, "Darwin arm64 pthread ABI");
_Static_assert(sizeof(struct sched_param) == 8 && _Alignof(struct sched_param) == 4, "Darwin sched_param ABI");

enum { capacity = 4 * PTHREAD_STACK_MIN };
static pthread_key_t key;
static unsigned char *storage;
static int token, parent, destroyed, initialised, cleared;
static pthread_t main_thread;
static void *main_top;
static size_t main_size;
static unsigned events;

// ARM64 runtimes can read the thread pointer before making any library
// calls in a fork child. A fresh pthread, or a zero pointer, loses its keys.
static int fork_keys(void) {
    pthread_t caller = pthread_self();
    const uint64_t before = __thread_selfid();
    if (!before || _pthread_threadid_self_np_direct() != before || pthread_self_is_exiting_np()) return 6;
    int status;
    pid_t pid = fork();
    if (!pid) {
        uintptr_t slots;
        __asm__ volatile ("mrs %0, tpidrro_el0" : "=r"(slots));
        if (!(slots & ~(uintptr_t)7)) _exit(1);
        uint64_t after = 0;
        if (pthread_threadid_np(caller, &after) || after == before || !after ||
            after != __thread_selfid() || after != _pthread_threadid_self_np_direct()) _exit(7);
        if (pthread_self() != caller || pthread_getspecific(key) != &parent) _exit(2);
        if (pthread_setspecific(key, &token) || pthread_getspecific(key) != &token) _exit(3);
        _exit(0);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 4;
    if (pthread_getspecific(key) != &parent || pthread_self() != caller || __thread_selfid() != before) return 5;
    return WEXITSTATUS(status);
}

static void cleanup(void *value) {
    if (value == &token && pthread_self_is_exiting_np() == 1) ++destroyed;
}

static void *scheduled(void *arg) {
    struct sched_param param;
    int policy;
    pthread_t self = pthread_self();
    if (pthread_getschedparam(self, &policy, &param) || policy != SCHED_RR ||
        memcmp(&param, arg, sizeof param)) return NULL;
    param.sched_priority = 15;
    if (pthread_setschedparam(self, SCHED_FIFO, &param) || pthread_getschedparam(self, &policy, NULL) ||
        policy != SCHED_FIFO || pthread_getschedparam(self, NULL, &param) || param.sched_priority != 15) return NULL;
    return arg;
}

static int scheduling(void) {
    // Darwin queries report a common range for every policy and preserve errno.
    const int policies[] = {SCHED_OTHER, SCHED_RR, SCHED_FIFO, -1};
    errno = EDOM;
    for (unsigned i = 0; i < sizeof policies / sizeof policies[0]; ++i) {
        if (sched_get_priority_min(policies[i]) != 15 || sched_get_priority_max(policies[i]) != 47 ||
            errno != EDOM) return 21;
    }
    int policy, inherit;
    pthread_attr_t attr;
    struct sched_param requested = {-1, {1, 2, 3, 4}}, actual;
    if (pthread_attr_init(&attr) || pthread_attr_getinheritsched(&attr, &inherit) || inherit != PTHREAD_INHERIT_SCHED ||
        pthread_attr_getschedpolicy(&attr, &policy) || policy != SCHED_OTHER ||
        pthread_attr_getschedparam(&attr, &actual) || actual.sched_priority != 31 || actual.__opaque[0] != 10) return 22;
    if (pthread_attr_setschedpolicy(&attr, SCHED_FIFO) || pthread_attr_setschedpolicy(&attr, 3) != EINVAL ||
        pthread_attr_getschedpolicy(&attr, &policy) || policy != SCHED_FIFO ||
        pthread_attr_setschedparam(&attr, &requested) || pthread_attr_getschedparam(&attr, &actual) ||
        memcmp(&actual, &requested, sizeof actual) ||
        pthread_attr_set_qos_class_np(&attr, QOS_CLASS_UTILITY, 0) != EINVAL) return 23;
    requested.sched_priority = 20;
    pthread_t worker;
    if (pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) || pthread_attr_setschedparam(&attr, &requested) ||
        pthread_create_suspended_np(&worker, &attr, scheduled, &requested) || pthread_attr_destroy(&attr)) return 24;
    if (pthread_getschedparam(worker, &policy, &actual) || policy != SCHED_FIFO ||
        memcmp(&actual, &requested, sizeof actual)) return 25;
    actual.sched_priority = 128;
    if (pthread_setschedparam(worker, SCHED_RR, &actual) != EINVAL ||
        pthread_setschedparam(worker, 3, &requested) != EINVAL ||
        pthread_getschedparam(worker, &policy, &actual) || policy != SCHED_FIFO ||
        memcmp(&actual, &requested, sizeof actual)) return 26;
    requested.sched_priority = 47;
    void *result;
    if (pthread_setschedparam(worker, SCHED_RR, &requested) ||
        thread_resume(pthread_mach_thread_np(worker)) != KERN_SUCCESS ||
        pthread_join(worker, &result) || result != &requested) return 27;
    if (pthread_getschedparam(worker, &policy, &actual) != ESRCH ||
        pthread_setschedparam(worker, SCHED_RR, &requested) != ESRCH ||
        pthread_getschedparam(main_thread, &policy, &actual) || policy != SCHED_OTHER ||
        actual.sched_priority != 31) return 28;
    return 0;
}

static void observe(unsigned event, pthread_t worker, void *address, size_t size) {
    (void)address;
    (void)size;
    events = 10 * events + event;
    if (event == PTHREAD_INTROSPECTION_THREAD_CREATE &&
        !pthread_introspection_setspecific_np(worker, key, &token)) ++initialised;
    if (event == PTHREAD_INTROSPECTION_THREAD_DESTROY &&
        !pthread_introspection_getspecific_np(worker, key)) ++cleared;
}

static void *run(void *arg) {
    volatile unsigned char local = 42;
    const uintptr_t frame = (uintptr_t)&local;
    pthread_t self = pthread_self();
    if (frame < (uintptr_t)storage || frame >= (uintptr_t)storage + capacity ||
        pthread_get_stackaddr_np(self) != storage + capacity || pthread_get_stacksize_np(self) != capacity) return NULL;
    if (pthread_get_stackaddr_np(main_thread) != main_top || pthread_get_stacksize_np(main_thread) != main_size ||
        mach_thread_self() != pthread_mach_thread_np(self)) return NULL;
    uint64_t id;
    char name[16];
    qos_class_t qos;
    int relative;
    if (pthread_main_np() || pthread_threadid_np(NULL, &id) || !id || pthread_self_is_exiting_np() ||
        id != __thread_selfid() || id != _pthread_threadid_self_np_direct() ||
        pthread_getspecific(key) != &token || pthread_setname_np("sdk.worker") || pthread_getname_np(self, name, sizeof(name)) ||
        strcmp(name, "sdk.worker") || pthread_get_qos_class_np(self, &qos, &relative) ||
        qos != QOS_CLASS_UTILITY || relative != -3 || qos_class_self() != qos) return NULL;
    if (pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, -2) ||
        pthread_set_qos_class_self_np(QOS_CLASS_UNSPECIFIED, 0) != EINVAL ||
        pthread_get_qos_class_np(self, &qos, &relative) || qos != QOS_CLASS_BACKGROUND ||
        relative != -2 || qos_class_self() != qos) return NULL;
    // The first framework lookup happens on a worker. Its provider table
    // must already include classes installed late in AppKit registration.
    void *kit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW | RTLD_LOCAL);
    if (!kit || !dlsym(kit, "OBJC_CLASS_$_NSLevelIndicator") || dlclose(kit)) return NULL;
    return arg;
}

int main(void) {
    void *allocation;
    if (posix_memalign(&allocation, 16384, capacity)) return 1;
    storage = allocation;
    storage[0] = 77;
    if (pthread_key_create(&key, cleanup) || pthread_setspecific(key, &parent)) return 2;
    int child = fork_keys();
    if (child) return 10 + child;
    main_thread = pthread_self();
    main_top = pthread_get_stackaddr_np(main_thread);
    main_size = pthread_get_stacksize_np(main_thread);
    if (!main_top || !main_size) return 16;
    size_t cpu = (size_t)-1;
    errno = 0;
    if (pthread_cpu_number_np(NULL) != EINVAL || errno != EINVAL ||
        pthread_cpu_number_np(&cpu) || cpu == (size_t)-1) return 17;
    pthread_introspection_hook_t previous = pthread_introspection_hook_install(observe);
    for (int legacy = 0; legacy < 2; ++legacy) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) || pthread_attr_set_qos_class_np(&attr, QOS_CLASS_UTILITY, -3)) return 3;
        if (legacy) {
            if (pthread_attr_setstackaddr(&attr, storage + capacity) || pthread_attr_setstacksize(&attr, capacity)) return 4;
        } else if (pthread_attr_setstack(&attr, storage, capacity)) return 5;
        void *base, *top;
        size_t size;
        if (pthread_attr_setstack(&attr, storage, PTHREAD_STACK_MIN - 1) != EINVAL ||
            pthread_attr_getstack(&attr, &base, &size) || base != storage || size != capacity ||
            pthread_attr_getstackaddr(&attr, &top) || top != storage + capacity) return 6;
        pthread_t worker;
        void *result;
        events = 0;
        int err = legacy ? pthread_create_suspended_np(&worker, &attr, run, &token)
                         : pthread_create(&worker, &attr, run, &token);
        if (err || pthread_attr_destroy(&attr)) return 7;
        qos_class_t qos;
        int relative;
        if (pthread_attr_getstacksize(&attr, &size) != EINVAL ||
            pthread_attr_getguardsize(&attr, &size) != EINVAL ||
            pthread_attr_get_qos_class_np(&attr, &qos, &relative) != EINVAL) return 18;
        mach_port_t port = legacy ? pthread_mach_thread_np(worker) : MACH_PORT_NULL;
        if (legacy && (events != 1 || !port || pthread_from_mach_thread_np(port) != worker ||
            pthread_get_qos_class_np(worker, &qos, &relative) || qos != QOS_CLASS_UTILITY ||
            relative != -3 || thread_resume(port) != KERN_SUCCESS)) return 19;
        if (pthread_join(worker, &result) || result != &token || storage[0] != 77 || events != 1234) return 8;
        if (legacy && pthread_from_mach_thread_np(port)) return 20;
    }
    if (!pthread_is_threaded_np() || pthread_introspection_hook_install(previous) != observe ||
        initialised != 2 || destroyed != 2 || cleared != 2 || pthread_getspecific(key) != &parent) return 9;
    if (pthread_key_delete(key)) return 10;
    free(storage);
    int error = scheduling();
    if (error) return error;
    puts("SDK threads passed");
    return 0;
}
