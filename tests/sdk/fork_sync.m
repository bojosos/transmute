#include <objc/objc-sync.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

// Keep monitors held at a known depth even between the worker's repeated
// @synchronized calls. Only the child should lose ownership at fork.
enum { worker_count = 3 };
struct Worker {
    unsigned long key;
    _Atomic int ready;
};
static struct Worker workers[worker_count];
static unsigned long caller;
static _Atomic int done;
static int child_checked;

static void *hold(void *argument) {
    struct Worker *worker = argument;
    id key = (id)&worker->key;
    if (objc_sync_enter(key) || !objc_sync_try_enter(key)) {
        worker->ready = -1;
        return NULL;
    }
    worker->ready = 1;
    do {
        @synchronized (key) {}
    } while (!done);
    if (objc_sync_exit(key) || objc_sync_exit(key) ||
        objc_sync_exit(key) != OBJC_SYNC_NOT_OWNING_THREAD_ERROR) return NULL;
    return worker;
}

static int fresh(id key) {
    if (objc_sync_exit(key) != OBJC_SYNC_NOT_OWNING_THREAD_ERROR || !objc_sync_try_enter(key)) return 0;
    @synchronized (key) {}
    return !objc_sync_exit(key) && objc_sync_exit(key) == OBJC_SYNC_NOT_OWNING_THREAD_ERROR;
}

static void child_handler(void) {
    if (child_checked || !fresh((id)&caller)) _exit(20);
    for (int i = 0; i < worker_count; ++i)
        if (!fresh((id)&workers[i].key)) _exit(21 + i);
    child_checked = 1;
}

int main(void) {
    pthread_t threads[worker_count];
    if (pthread_atfork(NULL, NULL, child_handler)) return 1;
    for (int i = 0; i < worker_count; ++i)
        if (pthread_create(&threads[i], NULL, hold, &workers[i])) return 2;
    for (int i = 0; i < worker_count; ++i) {
        while (!workers[i].ready) pthread_yield_np();
        if (workers[i].ready != 1 || objc_sync_try_enter((id)&workers[i].key)) return 3;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (objc_sync_enter((id)&caller) || objc_sync_enter((id)&caller)) return 4;
        const pid_t pid = fork();
        if (!pid) _exit(child_checked == 1 && fresh((id)&caller) ? 0 : 24);
        if (pid < 0) { perror("monitor fork"); return 5; }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid || status || child_checked) {
            fprintf(stderr, "monitor child status %d\n", status);
            return 6;
        }
        if (objc_sync_exit((id)&caller) || objc_sync_exit((id)&caller) ||
            objc_sync_exit((id)&caller) != OBJC_SYNC_NOT_OWNING_THREAD_ERROR) return 7;
        for (int i = 0; i < worker_count; ++i)
            if (objc_sync_try_enter((id)&workers[i].key)) return 8;
    }
    done = 1;
    for (int i = 0; i < worker_count; ++i) {
        void *result;
        if (pthread_join(threads[i], &result) || result != &workers[i] || !fresh((id)&workers[i].key)) return 9;
    }
    puts("SDK Objective-C monitor fork passed");
    return 0;
}
