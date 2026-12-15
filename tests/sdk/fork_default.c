#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// No ALCHEMY_FORK_MODE override. The direct fork import must select a
// process when the worker would have to share the parent's private state.
static volatile int private_value = 7;
static _Atomic int waiting;
static sem_t *permit;

static int reaped(pid_t pid) {
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void *identity(void *arg) { return arg; }

static int after_join(void) {
    pthread_t thread;
    int token;
    void *result;
    if (pthread_create(&thread, NULL, identity, &token) ||
        pthread_join(thread, &result) || result != &token) return 1;
    size_t page = (size_t)getpagesize();
    volatile pid_t *shared = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (shared == MAP_FAILED) return 2;
    pid_t pid = fork();
    if (!pid) {
        private_value = 12;
        *shared = getpid();
        _exit(0);
    }
    if (!reaped(pid) || *shared != pid || private_value != 7 || munmap((void *)shared, page)) return 3;
    return 0;
}

static void *wait_for_child(void *arg) {
    waiting = 1;
    return sem_wait(permit) ? NULL : arg;
}

static int with_waiter(void) {
    char name[32];
    snprintf(name, sizeof name, "/sdk-fw-%d", (int)getpid());
    permit = sem_open(name, O_CREAT | O_EXCL, 0600, 0U);
    if (permit == SEM_FAILED || sem_unlink(name)) return 4;
    pthread_t other;
    if (pthread_create(&other, NULL, wait_for_child, permit)) return 5;
    while (!waiting) pthread_yield_np();
    const pid_t pid = fork();
    if (!pid) {
        private_value = 42;
        _exit(sem_post(permit) || sem_close(permit));
    }
    if (!reaped(pid)) {
        sem_post(permit);
        pthread_join(other, NULL);
        return 6;
    }
    void *result;
    if (pthread_join(other, &result) || result != permit || sem_close(permit) || private_value != 7) return 7;
    return 0;
}

int main(void) {
    int result = after_join();
    if (result) return result;
    result = with_waiter();
    if (result) return result;
    if (alarm(60)) return 8;
    const pid_t pid = fork();
    if (!pid) _exit(alarm(0) != 0 || alarm(60) != 0 || alarm(0) == 0);
    if (!reaped(pid) || !alarm(0)) return 9;
    puts("SDK default fork passed");
    return 0;
}
