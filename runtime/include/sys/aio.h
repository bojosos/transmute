#ifndef ALCHEMY_SYS_AIO_H
#define ALCHEMY_SYS_AIO_H
#include <signal.h>
#include <fcntl.h>

struct aiocb {
    int aio_fildes;
    off_t aio_offset;
    volatile void *aio_buf;
    size_t aio_nbytes;
    int aio_reqprio;
    struct sigevent aio_sigevent;
    int aio_lio_opcode;
};

#define AIO_ALLDONE 1
#define AIO_CANCELED 2
#define AIO_NOTCANCELED 4
#define AIO_LISTIO_MAX 16
#define LIO_NOP 0
#define LIO_READ 1
#define LIO_WRITE 2
#define LIO_NOWAIT 1
#define LIO_WAIT 2

#ifdef __cplusplus
extern "C" {
#endif
int aio_read(struct aiocb *);
int aio_write(struct aiocb *);
int aio_fsync(int, struct aiocb *);
int aio_error(const struct aiocb *);
ssize_t aio_return(struct aiocb *);
int aio_cancel(int, struct aiocb *);
int aio_suspend(const struct aiocb *const [], int, const struct timespec *);
int lio_listio(int, struct aiocb *const [], int, struct sigevent *);
#ifdef __cplusplus
}
#endif
#endif
