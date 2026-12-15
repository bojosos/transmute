#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(sizeof(pthread_rwlock_t) == 200 && sizeof(pthread_rwlockattr_t) == 24, "Darwin LP64 rwlock layout");

static int await(_Atomic unsigned *word, unsigned value) {
    for (unsigned i = 0; i < 5000 && *word != value; ++i) usleep(1000);
    return *word == value;
}

struct page {
    _Atomic unsigned phase;
    pthread_rwlock_t lock;
};

static int exercise_aliases(struct page *first, struct page *alias, pthread_rwlockattr_t *attr);

static int shared_lock(void) {
    pthread_rwlockattr_t attr;
    int mode;
    if (pthread_rwlockattr_init(&attr) || pthread_rwlockattr_getpshared(&attr, &mode) ||
        mode != PTHREAD_PROCESS_PRIVATE || pthread_rwlockattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) ||
        pthread_rwlockattr_getpshared(&attr, &mode) || mode != PTHREAD_PROCESS_SHARED) return 1;

    char name[32];
    snprintf(name, sizeof name, "/arw-%d", getpid());
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return 2;
    if (ftruncate(fd, 16384)) { close(fd); shm_unlink(name); return 2; }
    struct page *first = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct page *alias = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int rc = close(fd) || first == MAP_FAILED || alias == MAP_FAILED || first == alias
        ? 3 : exercise_aliases(first, alias, &attr);
    if (alias != MAP_FAILED && munmap(alias, 16384)) rc = 7;
    if (first != MAP_FAILED && munmap(first, 16384)) rc = 7;
    if (shm_unlink(name)) rc = 7;
    return rc;
}

static int exercise_aliases(struct page *first, struct page *alias, pthread_rwlockattr_t *attr) {
    if (pthread_rwlock_init(&first->lock, attr) || pthread_rwlockattr_destroy(attr) ||
        pthread_rwlock_rdlock(&first->lock) || pthread_rwlock_tryrdlock(&alias->lock) ||
        pthread_rwlock_unlock(&first->lock) || pthread_rwlock_destroy(&alias->lock) != EBUSY) return 4;

    pid_t pid = fork();
    if (pid < 0) return 5;
    if (!pid) {
        if (pthread_rwlock_trywrlock(&alias->lock) != EBUSY ||
            pthread_rwlock_tryrdlock(&first->lock) || pthread_rwlock_unlock(&alias->lock)) _exit(1);
        alias->phase = 1;
        if (pthread_rwlock_wrlock(&alias->lock) || first->phase != 2) _exit(2);
        first->phase = 3;
        _exit(pthread_rwlock_unlock(&first->lock) ? 3 : 0);
    }
    int ready = await(&first->phase, 1), status;
    first->phase = 2;
    if (pthread_rwlock_unlock(&first->lock) || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) || !ready || alias->phase != 3) return 6;
    if (pthread_rwlock_trywrlock(&first->lock) || pthread_rwlock_unlock(&alias->lock) ||
        pthread_rwlock_destroy(&first->lock) || pthread_rwlock_tryrdlock(&alias->lock) != EINVAL) return 7;
    return 0;
}

static pthread_rwlock_t lock = PTHREAD_RWLOCK_INITIALIZER;
static _Thread_local unsigned number;
static _Atomic unsigned ready, handled, order;

static void on_signal(int signo) {
    if (signo == SIGUSR1) handled = number;
}

static void *contender(void *argument) {
    number = *(unsigned *)argument;
    struct sched_param param = {number == 3 ? 17 : 19, {0}};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &param)) return NULL;
    ready = number;
    if (number == 2 ? pthread_rwlock_rdlock(&lock) : pthread_rwlock_wrlock(&lock)) return NULL;
    order = order * 10 + number;
    return pthread_rwlock_unlock(&lock) ? NULL : argument;
}

int main(void) {
    int rc = shared_lock();
    if (rc) return rc;
    pthread_rwlock_t invalid = {0};
    if (pthread_rwlock_unlock(&invalid) != EINVAL || pthread_rwlock_wrlock(&lock) ||
        pthread_rwlock_destroy(&lock) != EBUSY || signal(SIGUSR1, on_signal) == SIG_ERR) return 8;
    // Queue in reverse priority order. A handler can run on a blocked
    // contender and must then return to the same wait without EINTR.
    unsigned numbers[] = {3, 2, 1};
    pthread_t workers[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (pthread_create(&workers[i], NULL, contender, &numbers[i]) || !await(&ready, numbers[i]) ||
            pthread_kill(workers[i], SIGUSR1) || !await(&handled, numbers[i]) || order) return 9;
    }
    if (pthread_rwlock_unlock(&lock)) return 10;
    for (unsigned i = 0; i < 3; ++i) {
        void *result;
        if (pthread_join(workers[i], &result) || result != &numbers[i]) return 11;
    }
    if (order != 123 || pthread_rwlock_destroy(&lock)) return 12;
    puts("SDK pthread rwlock passed");
    return 0;
}
