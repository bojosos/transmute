#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

// Fork from a pthread while the original main thread waits in pthread_join.
// The child inherits private copies of both stacks and only one live pthread.
static pthread_t original, caller;
static pthread_key_t key;
static volatile int *original_stack, *original_tls;
static _Thread_local volatile int number = 11;
static volatile unsigned trace;
static int *caller_errno;
static int failure;

static void record(unsigned digit) {
    if (pthread_self() != caller || &errno != caller_errno) failure = 1;
    trace = 10 * trace + digit;
}
static void prepare(void) { record(1); }
static void parent(void) { record(2); }
static void child(void) { record(3); }

static int check_wait(pid_t pid) {
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void *run(void *argument) {
    caller = pthread_self();
    caller_errno = &errno;
    if (pthread_main_np() || caller == original || &number == original_tls ||
        pthread_setspecific(key, argument)) return NULL;
    uint64_t before;
    if (pthread_threadid_np(caller, &before)) return NULL;
    void *top = pthread_get_stackaddr_np(caller);
    size_t size = pthread_get_stacksize_np(caller);
    number = 23;
    errno = EDOM;
    pid_t pid = fork();
    if (!pid) {
        uint64_t after;
        if (failure || trace != 13 || !pthread_main_np() || pthread_is_threaded_np() ||
            pthread_self() != caller || &errno != caller_errno || errno != EDOM ||
            pthread_getspecific(key) != argument || number != 23) _exit(21);
        if (pthread_threadid_np(original, &after) != ESRCH || pthread_threadid_np(caller, &after) ||
            after == before || pthread_get_stackaddr_np(caller) != top ||
            pthread_get_stacksize_np(caller) != size) _exit(22);
        if (*original_stack != 37 || *original_tls != 11) _exit(23);
        *original_stack = 42;
        *original_tls = 43;
        number = 44;
        pid_t second = fork();
        if (!second)
            _exit(trace != 1313 || failure || *original_stack != 42 || *original_tls != 43 || number != 44);
        if (!check_wait(second) || trace != 1312 || failure) _exit(24);
        // Returning a nonzero pthread result is not an exit status.
        return (void *)(uintptr_t)37;
    }
    if (!check_wait(pid) || failure || trace != 12 || pthread_self() != caller ||
        number != 23 || pthread_getspecific(key) != argument || *original_stack != 37 || *original_tls != 11)
        return NULL;
    return argument;
}

int main(void) {
    volatile int value = 37;
    original_stack = &value;
    original_tls = &number;
    original = pthread_self();
    if (pthread_key_create(&key, NULL) || pthread_atfork(prepare, parent, child)) return 1;
    pthread_t thread;
    void *result;
    if (pthread_create(&thread, NULL, run, &key)) return 2;
    if (pthread_join(thread, &result) || result != &key || value != 37 || number != 11 ||
        pthread_getspecific(key) || pthread_key_delete(key)) return 3;
    puts("SDK pthread caller fork passed");
    return 0;
}
