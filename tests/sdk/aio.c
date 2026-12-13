#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

_Static_assert(sizeof(struct aiocb) == 80, "Darwin LP64 control block");
_Static_assert(offsetof(struct aiocb, aio_sigevent) == 40, "Darwin notification");
_Static_assert(offsetof(struct aiocb, aio_lio_opcode) == 72, "Darwin list opcode");

static int wait_for(struct aiocb *request, ssize_t count) {
    const struct aiocb *list[] = { NULL, request };
    const struct timespec limit = { 5, 0 };
    if (aio_suspend(list, 2, &limit) || aio_error(request)) return 1;
    if (aio_return(request) != count) return 2;
    if (aio_return(request) != -1 || errno != EINVAL) return 3;
    return 0;
}

int main(void) {
    char name[] = "sdk-aio-XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || unlink(name)) return 1;
    if (write(fd, "abcdefgh", 8) != 8) return 2;
    char data[8] = {0};
    struct aiocb cb = { .aio_fildes = fd, .aio_offset = 2, .aio_buf = data, .aio_nbytes = 3 };
    if (aio_read(&cb) || wait_for(&cb, 3) || memcmp(data, "cde", 3)) return 3;
    if (lseek(fd, 0, SEEK_CUR) != 8) return 4;
    cb.aio_offset = 6;
    if (aio_write(&cb) || wait_for(&cb, 3)) return 5;
    if (aio_fsync(O_SYNC, &cb) || wait_for(&cb, 0)) return 6;
    if (lseek(fd, 0, SEEK_CUR) != 8) return 7;
    cb.aio_offset = 4;
    cb.aio_nbytes = sizeof data;
    if (aio_read(&cb) || wait_for(&cb, 5) || memcmp(data, "efcde", 5)) return 8;
    if (aio_error(&cb) != -1 || errno != EINVAL) return 9;
    if (aio_cancel(fd, NULL) != AIO_ALLDONE) return 10;
    cb.aio_offset = -1;
    if (aio_read(&cb) != -1 || errno != EINVAL) return 11;
    cb.aio_offset = 0;
    cb.aio_fildes = -1;
    if (aio_write(&cb) != -1 || errno != EBADF) return 12;
    cb.aio_fildes = fd;
    if (aio_fsync(99, &cb) != -1 || errno != EINVAL) return 13;

    char first[3] = {0}, last[3] = {0};
    struct aiocb left = { .aio_fildes = fd, .aio_buf = first, .aio_nbytes = 2,
                          .aio_lio_opcode = LIO_READ };
    struct aiocb right = { .aio_fildes = fd, .aio_offset = 7, .aio_buf = last, .aio_nbytes = 2,
                           .aio_lio_opcode = LIO_READ };
    struct aiocb nop = { .aio_fildes = -1, .aio_lio_opcode = LIO_NOP };
    struct aiocb *items[] = { &left, NULL, &nop, &right };
    if (lio_listio(LIO_WAIT, items, 4, NULL) || strcmp(first, "ab") || strcmp(last, "de")) return 14;
    if (aio_error(&left) || aio_error(&right) || aio_cancel(fd, &right) != AIO_ALLDONE) return 15;
    if (aio_return(&right) != 2 || aio_return(&left) != 2) return 16;
    if (aio_error(&nop) != -1 || errno != EINVAL) return 17;
    right.aio_lio_opcode = 99;
    if (lio_listio(LIO_NOWAIT, items, 4, NULL) != -1 || errno != EINVAL ||
        aio_error(&left) != -1 || errno != EINVAL) return 18;
    right.aio_lio_opcode = LIO_WRITE;
    memcpy(last, "XY", 2);
    if (lio_listio(LIO_NOWAIT, items, 4, NULL) ||
        wait_for(&left, 2) || wait_for(&right, 2)) return 19;
    if (pread(fd, data, 3, 6) != 3 || memcmp(data, "cXY", 3)) return 20;

    sigset_t blocked, pending, old;
    int number;
    if (sigemptyset(&blocked) || sigaddset(&blocked, SIGUSR1) || sigprocmask(SIG_BLOCK, &blocked, &old)) return 21;
    left.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
    left.aio_sigevent.sigev_signo = SIGUSR1;
    if (aio_read(&left) || wait_for(&left, 2)) return 22;
    if (sigpending(&pending) || !sigismember(&pending, SIGUSR1) ||
        sigwait(&blocked, &number) || number != SIGUSR1) return 23;
    struct sigevent completion = left.aio_sigevent;
    left.aio_sigevent.sigev_notify = SIGEV_NONE;
    if (lio_listio(LIO_NOWAIT, items, 4, &completion) ||
        wait_for(&left, 2) || wait_for(&right, 2)) return 24;
    if (sigpending(&pending) || !sigismember(&pending, SIGUSR1) || sigwait(&blocked, &number) ||
        number != SIGUSR1 || sigprocmask(SIG_SETMASK, &old, NULL)) return 25;

    int q = kqueue();
    if (q < 0) return 26;
    left.aio_sigevent.sigev_notify = SIGEV_KEVENT;
    left.aio_sigevent.sigev_signo = q;
    left.aio_sigevent.sigev_value.sival_ptr = &number;
    const struct timespec limit = { 5, 0 };
    struct kevent64_s event;
    if (aio_read(&left) || kevent64(q, NULL, 0, &event, 1, 0, &limit) != 1) return 27;
    if (event.ident != (uintptr_t)&left || event.filter != EVFILT_AIO ||
        event.udata != (uintptr_t)&number || event.ext[0] != 0 || event.ext[1] != 2) return 28;
    if (aio_return(&left) != -1 || errno != EINVAL ||
        kevent64(q, NULL, 0, &event, 1, KEVENT_FLAG_IMMEDIATE, NULL) || close(q)) return 29;

    left.aio_sigevent.sigev_notify = SIGEV_NONE;
    if (aio_read(&left)) return 30;
    int cancel = aio_cancel(fd, &left);
    if (cancel == AIO_CANCELED) {
        if (aio_error(&left) != ECANCELED || aio_return(&left) != -1 || errno != ECANCELED) return 31;
    } else if ((cancel != AIO_ALLDONE && cancel != AIO_NOTCANCELED) || wait_for(&left, 2)) return 32;
    // Rejection is atomic, even if a later entry repeats the first one.
    struct aiocb *duplicate[] = { &left, &right, &left };
    if (lio_listio(LIO_NOWAIT, duplicate, 3, NULL) != -1 || errno != EINVAL ||
        aio_error(&left) != -1 || errno != EINVAL || aio_error(&right) != -1 || errno != EINVAL) return 33;
    struct sigevent invalid = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGKILL };
    if (lio_listio(LIO_WAIT, items, 4, &invalid) != -1 || errno != EINVAL ||
        aio_error(&left) != -1 || errno != EINVAL) return 34;
    left.aio_sigevent.sigev_notify = SIGEV_THREAD;
    if (aio_read(&left) != -1 || errno != EINVAL) return 35;
    left.aio_sigevent.sigev_notify = SIGEV_NONE;
    int pair[2];
    if (pipe(pair)) return 36;
    left.aio_fildes = pair[0];
    if (aio_read(&left) != -1 || errno != ESPIPE || close(pair[0]) || close(pair[1])) return 37;

    // Replacing a descriptor drains or cancels an outstanding request on
    // its original open file. It cannot redirect the read to the new file.
    char second[] = "sdk-aio-second-XXXXXX";
    int other = mkstemp(second);
    if (other < 0 || unlink(second) || write(other, "99", 2) != 2) return 38;
    left.aio_fildes = fd;
    memset(first, 0, sizeof first);
    if (aio_read(&left) || dup2(other, fd) != fd || close(other)) return 39;
    int saved = aio_error(&left);
    if (saved == ECANCELED) {
        if (aio_return(&left) != -1 || errno != ECANCELED || first[0]) return 40;
    } else if (saved || aio_return(&left) != 2 || strcmp(first, "ab")) return 41;
    if (aio_read(&left) || wait_for(&left, 2) || strcmp(first, "99") || close(fd)) return 42;
    puts("SDK asynchronous I/O passed");
    return 0;
}
