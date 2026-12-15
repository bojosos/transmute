#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

// Exercise signals that normally get ignored, resume, stop or terminate.
static const int signals[] = {SIGURG, SIGCHLD, SIGCONT, SIGTSTP, SIGTTIN, SIGTTOU, SIGUSR1};
static volatile sig_atomic_t caught;
static volatile sig_atomic_t interrupt;

static void capture(int signo) { caught = caught ? -1 : signo; }
static void interrupt_wait(int signo) { interrupt = signo; }

static int send_byte(int fd, unsigned char value) { return write(fd, &value, 1) == 1; }

static int receive_byte(int fd) {
    struct pollfd ready = {fd, POLLIN, 0};
    unsigned char value;
    if (poll(&ready, 1, 5000) != 1 || read(fd, &value, 1) != 1) return -1;
    return value;
}

static int interrupted(int events, int signo) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        struct timeval timeout = {2, 0};
        caught = 0;
        if (!send_byte(events, 'S')) return 0;
        const int result = select(0, NULL, NULL, NULL, &timeout);
        if (result == -1 && errno == EINTR && caught == signo) return send_byte(events, caught);
        // A handler can run after publishing readiness but before entering
        // select. Retry only that race, never a missing or wrong handler.
        if (result != 0 || caught != signo) return 0;
    }
    return 0;
}

static int child(int events, int replies) {
    struct sigaction action = {0};
    // An unlinked, empty semaphore cannot wake us accidentally. Signals
    // must reach this provider even while the guest is blocked inside it.
    char name[32];
    snprintf(name, sizeof name, "/sdk-sig-%d", (int)getpid());
    sem_t *empty = sem_open(name, O_CREAT | O_EXCL, 0600, 0U);
    action.sa_handler = interrupt_wait;
    if (empty == SEM_FAILED || sem_unlink(name) || sigaction(SIGUSR2, &action, NULL) ||
        !send_byte(events, 'W')) return 51;
    if (sem_wait(empty) != -1 || errno != EINTR || interrupt != SIGUSR2 ||
        signal(SIGUSR2, SIG_IGN) == SIG_ERR || sem_trywait(empty) != -1 || errno != EAGAIN ||
        sem_close(empty) || !send_byte(events, 'w')) return 52;
    action.sa_handler = capture;
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; ++i) {
        if (sigaction(signals[i], &action, NULL) || !interrupted(events, signals[i])) return 10 + signals[i];
    }

    // The parent posts each signal before replying. Masking must retain it,
    // and SIG_IGN must discard both that pending instance and the next one.
    sigset_t blocked, pending;
    caught = 0;
    if (sigemptyset(&blocked) || sigaddset(&blocked, SIGUSR1) || sigprocmask(SIG_BLOCK, &blocked, NULL) ||
        !send_byte(events, 'B') || receive_byte(replies) != 'b' ||
        sigpending(&pending) || sigismember(&pending, SIGUSR1) != 1 || caught) return 41;
    if (signal(SIGUSR1, SIG_IGN) == SIG_ERR || sigpending(&pending) || sigismember(&pending, SIGUSR1) ||
        sigprocmask(SIG_UNBLOCK, &blocked, NULL) || !send_byte(events, 'I') || receive_byte(replies) != 'i') return 42;
    struct timeval zero = {0};
    if (sigaction(SIGUSR1, &action, NULL) || select(0, NULL, NULL, NULL, &zero) ||
        sigpending(&pending) || sigismember(&pending, SIGUSR1) || caught) return 43;

    // The same SIGTSTP must now stop us. SIGCONT must both resume us and
    // run the handler, even if the parent already consumed WCONTINUED.
    if (signal(SIGTSTP, SIG_DFL) == SIG_ERR || !send_byte(events, 'T')) return 44;
    for (int i = 0; !caught && i < 50; ++i) {
        struct timeval short_wait = {0, 100000};
        if (select(0, NULL, NULL, NULL, &short_wait) < 0 && errno != EINTR) return 45;
    }
    if (caught != SIGCONT || !send_byte(events, caught) || receive_byte(replies) != 'C') return 46;
    return 0;
}

static int wait_status(pid_t pid, int *status, int options) {
    for (int i = 0; i < 500; ++i) {
        const pid_t result = waitpid(pid, status, options | WNOHANG);
        if (result == pid) return 1;
        if (result == -1 && errno != EINTR) return 0;
        usleep(10000);
    }
    return 0;
}

static int parent(pid_t pid, int events, int replies, int *status) {
    if (receive_byte(events) != 'W') return 0;
    // A signal sent between publishing readiness and entering sem_wait
    // can run at the ordinary provider boundary. Retry that race.
    struct pollfd ready = {events, POLLIN, 0};
    for (int attempt = 0; attempt < 30; ++attempt) {
        if (kill(pid, SIGUSR2)) return 0;
        if (poll(&ready, 1, 100) == 1) break;
    }
    if (receive_byte(events) != 'w') return 0;
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; ++i) {
        int event = receive_byte(events);
        if (event != 'S') return 0;
        for (int attempt = 0; event == 'S' && attempt < 3; ++attempt) {
            if (attempt) usleep(10000);
            if (kill(pid, signals[i])) return 0;
            event = receive_byte(events);
        }
        if (event != signals[i]) {
            fprintf(stderr, "expected handler for signal %d, received %d\n", signals[i], event);
            return 0;
        }
    }
    if (receive_byte(events) != 'B' || kill(pid, SIGUSR1) || !send_byte(replies, 'b') ||
        receive_byte(events) != 'I' || kill(pid, SIGUSR1) || !send_byte(replies, 'i')) return 0;
    if (receive_byte(events) != 'T' || kill(pid, SIGTSTP) || !wait_status(pid, status, WUNTRACED) ||
        !WIFSTOPPED(*status) || WSTOPSIG(*status) != SIGTSTP) return 0;
    if (kill(pid, SIGCONT) || !wait_status(pid, status, WCONTINUED) || !WIFCONTINUED(*status) ||
        receive_byte(events) != SIGCONT || !send_byte(replies, 'C')) return 0;
    return wait_status(pid, status, 0) && WIFEXITED(*status) && !WEXITSTATUS(*status);
}

int main(void) {
    int events[2], replies[2];
    if (pipe(events) || pipe(replies)) return 1;
    const pid_t pid = fork();
    if (pid < 0) return 2;
    if (!pid) {
        close(events[0]);
        close(replies[1]);
        _exit(child(events[1], replies[0]));
    }
    close(events[1]);
    close(replies[0]);
    int status = -1;
    if (!parent(pid, events[0], replies[1], &status)) {
        if (status == -1 || WIFSTOPPED(status) || WIFCONTINUED(status)) {
            kill(pid, SIGKILL);
            wait_status(pid, &status, 0);
        }
        fprintf(stderr, "fork signal child wait status %#x\n", status);
        return 3;
    }
    close(events[0]);
    close(replies[1]);
    puts("SDK fork signals passed");
    return 0;
}
