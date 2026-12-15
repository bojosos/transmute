#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static pthread_t caller, live, suspended;
static uint64_t caller_id, live_id, suspended_id;
static pthread_key_t key;
static sem_t *permits;
static int tokens[3];
static _Thread_local volatile unsigned local = 17;
static volatile unsigned *peer_stack, *peer_tls;
static volatile unsigned char *heap;
static _Atomic unsigned ready, phase, resumed;
static volatile unsigned trace;
enum { middle = 2048, last = 4095 };
static const struct sched_param caller_param = {20, {1, 2, 3, 4}};
static const struct sched_param child_param = {35, {4, 3, 2, 1}};

static int caller_schedule(int policy, const struct sched_param *expected) {
    int observed;
    struct sched_param param;
    return !pthread_getschedparam(caller, &observed, &param) && policy == observed &&
           !memcmp(expected, &param, sizeof param);
}

static void prepare(void) { trace = trace * 10 + 1; }
static void parent(void) { trace = trace * 10 + 2; }
static void child(void) { trace = trace * 10 + 3; }

static void *publish(void *token) {
    // Keep an untouched page between two live values. Its address remains
    // usable in the child even if the snapshot omitted the zero page.
    volatile unsigned stack[last + 1] = {41};
    stack[last] = 45;
    if (local != 17 || pthread_getspecific(key) || pthread_setspecific(key, token)) {
        ready = 2;
        return NULL;
    }
    local = 42;
    peer_stack = stack;
    peer_tls = &local;
    heap[0] = 43;
    heap[63] = 44;
    ready = 1;
    // Keep the worker in guest code throughout capture. Once fork returns,
    // yield while the child checks its copies, then verify the parent's bytes.
    while (!phase) {}
    while (phase == 1) pthread_yield_np();
    return stack[0] == 41 && !stack[middle] && stack[last] == 45 &&
           local == 42 && heap[0] == 43 && heap[63] == 44 &&
           pthread_getspecific(key) == token ? token : NULL;
}

static void *resume_once(void *token) {
    resumed = 1;
    return token;
}

static void *fresh(void *token) {
    uint64_t id;
    int policy;
    struct sched_param param;
    if (pthread_main_np() || pthread_threadid_np(NULL, &id) || !id ||
        id == caller_id || id == live_id || id == suspended_id ||
        pthread_self() == live || pthread_self() == suspended ||
        pthread_getschedparam(pthread_self(), &policy, &param) || policy != SCHED_OTHER || param.sched_priority != 31 ||
        local != 17 || pthread_getspecific(key)) return NULL;
    local = 99;
    return token;
}

static int check_child(void) {
    uint64_t id;
    if (trace != 13 || !pthread_main_np() || pthread_is_threaded_np() ||
        pthread_self() != caller || resumed || phase) return 31;
    if (sem_trywait(permits)) return 43;
    if (pthread_threadid_np(live, &id) != ESRCH || pthread_threadid_np(suspended, &id) != ESRCH) return 32;
    int policy;
    if (!caller_schedule(SCHED_FIFO, &caller_param) || pthread_getschedparam(live, &policy, NULL) != ESRCH ||
        pthread_getschedparam(suspended, &policy, NULL) != ESRCH ||
        pthread_setschedparam(caller, SCHED_RR, &child_param)) return 48;
    if (pthread_getspecific(key) != &tokens[0] || local != 21 || peer_tls == &local) return 33;
    if (*peer_stack != 41 || peer_stack[middle] || peer_stack[last] != 45 ||
        *peer_tls != 42 || heap[0] != 43 || heap[63] != 44) return 34;
    *peer_stack = 51;
    peer_stack[middle] = 56;
    peer_stack[last] = 57;
    *peer_tls = 52;
    heap[0] = 53;
    heap[63] = 54;
    local = 55;
    if (pthread_setspecific(key, &tokens[2])) return 35;
    pthread_t thread;
    void *result;
    if (pthread_create(&thread, NULL, fresh, &tokens[2]) || pthread_join(thread, &result) ||
        result != &tokens[2] || !pthread_is_threaded_np()) return 36;
    // Allocating a new stack and TLS must not recycle a vanished worker's storage.
    if (*peer_stack != 51 || peer_stack[middle] != 56 || peer_stack[last] != 57 ||
        *peer_tls != 52 || heap[0] != 53 || heap[63] != 54 ||
        local != 55 || pthread_getspecific(key) != &tokens[2]) return 37;
    // The vanished thread is absent from both rosters. A second fork must
    // preserve its dormant storage and the child's write to the empty page.
    const pid_t next = fork();
    if (!next) {
        if (trace != 1313 || *peer_stack != 51 || peer_stack[middle] != 56 ||
            peer_stack[last] != 57 || *peer_tls != 52 || local != 55) _exit(39);
        if (!caller_schedule(SCHED_RR, &child_param)) _exit(49);
        peer_stack[middle] = 99;
        if (sem_trywait(permits) || sem_close(permits)) _exit(44);
        _exit(0);
    }
    int status;
    if (next < 0 || waitpid(next, &status, 0) != next || status || trace != 1312 ||
        peer_stack[middle] != 56) return 40;
    if (sem_trywait(permits) != -1 || errno != EAGAIN || sem_close(permits)) return 45;
    return 0;
}

static int fork_with_peers(void) {
    if (pthread_setschedparam(caller, SCHED_FIFO, &caller_param)) return 50;
    char name[32];
    snprintf(name, sizeof name, "/sdk-peer-%d", (int)getpid());
    permits = sem_open(name, O_CREAT | O_EXCL, 0600, 2U);
    if (permits == SEM_FAILED || sem_unlink(name)) return 46;
    if (pthread_create_suspended_np(&suspended, NULL, resume_once, &tokens[2]) ||
        pthread_threadid_np(suspended, &suspended_id) || !suspended_id) return 4;
    const mach_port_t port = pthread_mach_thread_np(suspended);
    if (!port || pthread_create(&live, NULL, publish, &tokens[1])) return 5;
    while (!ready) pthread_yield_np();
    if (ready != 1 || pthread_threadid_np(live, &live_id) || !live_id ||
        !pthread_is_threaded_np() || resumed) {
        phase = 2;
        return 6;
    }

    errno = 0;
    const pid_t pid = fork();
    if (!pid) _exit(check_child());
    const int fork_error = errno;
    phase = 1;
    int status = -1;
    const pid_t waited = pid > 0 ? waitpid(pid, &status, 0) : -1;
    const int wait_error = errno;
    phase = 2;
    const int failed = pid < 0 || waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) || trace != 12;
    if (failed)
        fprintf(stderr, "fork threads pid=%d fork_errno=%d wait=%d wait_errno=%d status=%#x handlers=%u\n",
                pid, fork_error, waited, wait_error, status, trace);
    void *result;
    if (pthread_join(live, &result) || result != &tokens[1]) return 7;
    if (resumed || thread_resume(port) != KERN_SUCCESS || pthread_join(suspended, &result) ||
        result != &tokens[2] || !resumed) return 8;
    if (failed) return 9;
    if (!caller_schedule(SCHED_FIFO, &caller_param)) return 51;
    if (sem_trywait(permits) != -1 || errno != EAGAIN || sem_post(permits) || sem_close(permits)) return 47;
    if (pthread_self() != caller || pthread_getspecific(key) != &tokens[0] ||
        local != 21 || heap[0] != 43 || heap[63] != 44) return 10;
    return 0;
}

static int borrowed_stack(void) {
    // A caller-supplied stack cannot be captured as a runtime-owned mapping.
    // This refusal needs no race against a worker entering a host callback.
    enum { capacity = 4 * PTHREAD_STACK_MIN };
    void *storage, *result;
    pthread_attr_t attr;
    ready = phase = trace = 0;
    if (posix_memalign(&storage, PTHREAD_STACK_MIN, capacity) || pthread_attr_init(&attr) ||
        pthread_attr_setstack(&attr, storage, capacity) || pthread_create(&live, &attr, publish, &tokens[1]) ||
        pthread_attr_destroy(&attr)) return 11;
    while (!ready) pthread_yield_np();
    if (ready != 1) return 12;
    errno = 0;
    const pid_t pid = fork();
    if (!pid) _exit(38);
    const int error = errno;
    phase = 2;
    if (pthread_join(live, &result) || result != &tokens[1]) return 13;
    free(storage);
    if (pid != -1 || error != ENOTSUP || trace != 12) {
        int status = -1;
        if (pid > 0) waitpid(pid, &status, 0);
        fprintf(stderr, "borrowed stack fork pid=%d errno=%d status=%#x handlers=%u\n", pid, error, status, trace);
        return 14;
    }
    return 0;
}

// SIGALRM stays blocked. Wait for a real expiry without relying on a
// particular scheduling delay or blocking indefinitely in sigwait.
static int alarm_arrives(void) {
    sigset_t pending;
    for (unsigned attempt = 0; attempt < 500; ++attempt) {
        if (sigpending(&pending)) return 0;
        if (sigismember(&pending, SIGALRM) == 1) return 1;
        usleep(10000);
    }
    return 0;
}

static int fork_with_alarm(void) {
    sigset_t alarms, saved, pending;
    if (sigemptyset(&alarms) || sigaddset(&alarms, SIGALRM) ||
        sigprocmask(SIG_BLOCK, &alarms, &saved) || kill(getpid(), SIGALRM) || alarm(120)) return 15;
    // Fork immediately after the first arm, then again with the same helper
    // waiting on a disarmed timer. Both children start without a timer.
    for (unsigned pass = 0; pass < 2; ++pass) {
        trace = 0;
        const pid_t pid = fork();
        if (!pid) {
            sigset_t mask;
            if (trace != 13 || pthread_is_threaded_np() ||
                sigprocmask(SIG_SETMASK, NULL, &mask) || sigismember(&mask, SIGALRM) != 1 ||
                sigpending(&pending) || sigismember(&pending, SIGALRM) != 0 || alarm(0)) _exit(41);
            if (!pass && (alarm(10) || !alarm(0) || ualarm(1000, 0) || !alarm_arrives())) _exit(42);
            _exit(0);
        }
        int status = -1;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) ||
            trace != 12 || (alarm(0) != 0) != (pass == 0) ||
            sigpending(&pending) || sigismember(&pending, SIGALRM) != 1) {
            fprintf(stderr, "alarm fork pass=%u pid=%d errno=%d status=%#x handlers=%u\n", pass, pid, errno, status, trace);
            return 16;
        }
    }
    // The parent's pending signal survives both forks. Its original helper
    // can still deliver a newly armed one-shot timer afterwards.
    int number;
    if (sigwait(&alarms, &number) || number != SIGALRM || ualarm(1000, 0) || !alarm_arrives() ||
        sigwait(&alarms, &number) || number != SIGALRM || sigprocmask(SIG_SETMASK, &saved, NULL)) return 17;
    return 0;
}

int main(void) {
    const char *mode = getenv("ALCHEMY_FORK_MODE");
    if (!mode || strcmp(mode, "process")) return 1;
    caller = pthread_self();
    local = 21;
    heap = malloc(64);
    if (!heap || !pthread_main_np() || pthread_threadid_np(caller, &caller_id) || !caller_id ||
        pthread_key_create(&key, NULL) || pthread_setspecific(key, &tokens[0]) ||
        pthread_atfork(prepare, parent, child)) return 2;
    int error = fork_with_peers();
    if (!error) error = borrowed_stack();
    if (!error) error = fork_with_alarm();
    if (error) return error;
    if (pthread_key_delete(key)) return 3;
    free((void *)heap);
    puts("SDK fork threads passed");
    return 0;
}
