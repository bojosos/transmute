#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

extern int nanosleep_nocancel(const struct timespec *, struct timespec *) __asm__("_nanosleep$NOCANCEL");

static _Atomic unsigned ready, release_target;
static pthread_key_t key;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_t target;
static unsigned trace, initialized, reached_nocancel;

static int await_ready(void) {
    for (unsigned i = 0; i < 2000 && !ready; ++i) usleep(1000);
    return ready == 1;
}

static void record(void *value) {
    int state, type;
    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &state) || state != PTHREAD_CANCEL_DISABLE ||
        pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, &type) || type != PTHREAD_CANCEL_DEFERRED) {
        trace = 999;
        return;
    }
    trace = trace * 10 + *(unsigned *)value;
}

static void *sleeper(void *value) {
    unsigned first = 1, second = 2;
    if (pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL) || pthread_setspecific(key, value)) return NULL;
    pthread_cleanup_push(record, &first);
    pthread_cleanup_push(record, &second);
    ready = 1;
    sleep(3);
    pthread_cleanup_pop(0);
    pthread_cleanup_pop(0);
    return NULL;
}

static void *pending(void *unused) {
    (void)unused;
    const struct timespec zero = {0, 0};
    int old;
    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old) || old != PTHREAD_CANCEL_ENABLE ||
        pthread_cancel(pthread_self())) return NULL;
    pthread_testcancel();
    if (nanosleep(&zero, NULL) || pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old) ||
        old != PTHREAD_CANCEL_DISABLE || nanosleep_nocancel(&zero, NULL)) return NULL;
    reached_nocancel = 1;
    nanosleep(&zero, NULL);
    return NULL;
}

static void interrupted_init(void) {
    ready = 1;
    usleep(900000);
    initialized = 99;
}

static void normal_init(void) { ++initialized; }

static void *initialize(void *unused) {
    (void)unused;
    pthread_once(&once, interrupted_init);
    return NULL;
}

static void *wait_for_release(void *value) {
    for (unsigned i = 0; i < 2000 && !release_target; ++i) usleep(1000);
    return value;
}

static void *join_target(void *unused) {
    (void)unused;
    ready = 1;
    pthread_join(target, NULL);
    return NULL;
}

int main(void) {
    pthread_t thread;
    void *result;
    unsigned last = 3;
    if (pthread_key_create(&key, record) || pthread_create(&thread, NULL, sleeper, &last) || !await_ready() ||
        pthread_cancel(thread) || pthread_join(thread, &result) || result != PTHREAD_CANCELED ||
        trace != 213 || pthread_key_delete(key)) return 1;

    if (pthread_create(&thread, NULL, pending, NULL) || pthread_join(thread, &result) ||
        result != PTHREAD_CANCELED || reached_nocancel != 1) return 2;

    ready = 0;
    if (pthread_create(&thread, NULL, initialize, NULL) || !await_ready() || pthread_cancel(thread) ||
        pthread_join(thread, &result) || result != PTHREAD_CANCELED || pthread_once(&once, normal_init) ||
        pthread_once(&once, normal_init) || initialized != 1) return 3;

    ready = 0;
    if (pthread_create(&target, NULL, wait_for_release, &last) ||
        pthread_create(&thread, NULL, join_target, NULL) || !await_ready()) return 4;
    usleep(10000); // Allow the joiner to reach the blocked wait as well as the entry check.
    if (pthread_cancel(thread) || pthread_join(thread, &result) || result != PTHREAD_CANCELED) return 5;
    release_target = 1;
    if (pthread_join(target, &result) || result != &last) return 6;

    puts("SDK pthread cancellation passed");
    return 0;
}
