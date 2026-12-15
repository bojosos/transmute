#include <errno.h>
#include <pthread.h>
#include <pthread/introspection.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

// Keep more joinable results than Alchemy allows live host workers. Wait
// for TERMINATE in small batches without consuming any of those results.
enum { batch = 8, count = 1056 };
static pthread_t threads[count];
static unsigned tokens[count];
static _Atomic unsigned created, started, terminated, destroyed;
static void *first_top;
static size_t first_size;
static uint64_t first_id;

static void hook(unsigned event, pthread_t thread, void *address, size_t size) {
    (void)thread;
    (void)address;
    (void)size;
    switch (event) {
        case PTHREAD_INTROSPECTION_THREAD_CREATE: ++created; break;
        case PTHREAD_INTROSPECTION_THREAD_START: ++started; break;
        case PTHREAD_INTROSPECTION_THREAD_TERMINATE: ++terminated; break;
        case PTHREAD_INTROSPECTION_THREAD_DESTROY: ++destroyed; break;
    }
}

static void *worker(void *argument) {
    unsigned index = *(unsigned *)argument;
    if (!index) {
        pthread_t self = pthread_self();
        first_top = pthread_get_stackaddr_np(self);
        first_size = pthread_get_stacksize_np(self);
        if (pthread_threadid_np(self, &first_id)) first_id = 0;
    }
    if (index & 1) pthread_exit(argument);
    return argument;
}

int main(void) {
    pthread_introspection_hook_t previous = pthread_introspection_hook_install(hook);
    for (unsigned i = 0; i < count; ++i) {
        tokens[i] = i;
        if (pthread_create(&threads[i], NULL, worker, &tokens[i])) return 1;
        if ((i + 1) % batch == 0) {
            for (unsigned tries = 0; tries < 2000 && terminated < i + 1; ++tries) usleep(1000);
            if (terminated != i + 1) return 2;
        }
    }
    if (created != count || started != count || terminated != count || destroyed) return 3;
    uint64_t id;
    if (!first_top || !first_size || !first_id || pthread_threadid_np(threads[0], &id) ||
        id != first_id || pthread_get_stackaddr_np(threads[0]) != first_top ||
        pthread_get_stacksize_np(threads[0]) != first_size) return 4;
    if (pthread_detach(threads[0])) return 5;
    for (unsigned i = count - 1; i > 0; --i) {
        void *result = NULL;
        if (pthread_join(threads[i], &result) || result != &tokens[i]) return 6;
    }
    if (destroyed != count || pthread_join(threads[1], NULL) != ESRCH) return 7;
    if (pthread_introspection_hook_install(previous) != hook) return 8;
    puts("SDK pthread backlog passed");
    return 0;
}
