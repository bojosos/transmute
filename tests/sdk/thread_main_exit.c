#include <pthread.h>
#include <pthread/private.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static pthread_t target;
static pthread_key_t key;
static int token;
static _Atomic unsigned cleaned, key_done, join_requested, joined, last_done;

static int await(_Atomic unsigned *flag) {
    for (unsigned i = 0; i < 2000 && !*flag; ++i) usleep(1000);
    return *flag == 1;
}

static void cleanup(void *value) {
    cleaned = !cleaned && value == &token && pthread_self_is_exiting_np() ? 1 : 2;
}

static void destroy_key(void *value) {
    key_done = !key_done && value == &token && cleaned == 1 && pthread_self_is_exiting_np() &&
               !pthread_getspecific(key) ? 1 : 2;
}

static void *wait_for_joiner(void *value) {
    return await(&join_requested) ? value : NULL;
}

static void *last_worker(void *value) {
    usleep(30000);
    last_done = value == &token && pthread_mach_thread_np(pthread_self()) ? 1 : 2;
    return NULL;
}

static void *join_after_main(void *value) {
    if (!await(&key_done) || !pthread_mach_thread_np(pthread_self())) return NULL;
    // Let the initial thread enter its wait while the target remains live.
    // The target must still be joinable by this guest pthread.
    usleep(30000);
    join_requested = 1;
    void *result;
    if (pthread_join(target, &result) || result != value) return NULL;
    pthread_t late;
    if (pthread_create(&late, NULL, last_worker, value) || pthread_detach(late)) return NULL;
    joined = 1;
    return NULL;
}

static void verify_exit(void) {
    if (cleaned != 1 || key_done != 1 || !joined || last_done != 1) _Exit(9);
    puts("SDK pthread main exit passed");
}

int main(void) {
    if (pthread_key_create(&key, destroy_key) || pthread_setspecific(key, &token) ||
        pthread_create(&target, NULL, wait_for_joiner, &token)) return 1;
    pthread_t joiner;
    if (pthread_create(&joiner, NULL, join_after_main, &token) || pthread_detach(joiner) ||
        atexit(verify_exit)) return 2;
    pthread_cleanup_push(cleanup, &token);
    pthread_exit(&token);
    pthread_cleanup_pop(0);
    return 3;
}
