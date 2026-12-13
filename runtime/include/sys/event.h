#ifndef ALCHEMY_SYS_EVENT_H
#define ALCHEMY_SYS_EVENT_H

#include <sys/types.h>

/* The classic Darwin event record keeps four-byte alignment even on LP64. */
#pragma pack(push, 4)
struct kevent {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void *udata;
};
#pragma pack(pop)

struct kevent64_s {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[2];
};

#define EVFILT_READ     (-1)
#define EVFILT_WRITE    (-2)
#define EVFILT_AIO      (-3)
#define EVFILT_VNODE    (-4)
#define EVFILT_PROC     (-5)
#define EVFILT_TIMER    (-7)
#define EVFILT_MACHPORT (-8)
#define EVFILT_USER     (-10)

#define EV_ADD      0x0001
#define EV_DELETE   0x0002
#define EV_ENABLE   0x0004
#define EV_DISABLE  0x0008
#define EV_ONESHOT  0x0010
#define EV_CLEAR    0x0020
#define EV_RECEIPT  0x0040
#define EV_DISPATCH 0x0080
#define EV_ERROR    0x4000
#define EV_EOF      0x8000
#define KEVENT_FLAG_IMMEDIATE 1u

#define NOTE_FFNOP      0x00000000u
#define NOTE_FFAND      0x40000000u
#define NOTE_FFOR       0x80000000u
#define NOTE_FFCOPY     0xc0000000u
#define NOTE_FFCTRLMASK 0xc0000000u
#define NOTE_FFLAGSMASK 0x00ffffffu
#define NOTE_TRIGGER    0x01000000u

#define NOTE_SECONDS    0x01
#define NOTE_USECONDS   0x02
#define NOTE_NSECONDS   0x04
#define NOTE_ABSOLUTE   0x08
#define NOTE_LEEWAY     0x10
#define NOTE_CRITICAL   0x20
#define NOTE_BACKGROUND 0x40
#define NOTE_MACHTIME   0x100

#define NOTE_DELETE     0x01
#define NOTE_WRITE      0x02
#define NOTE_EXTEND     0x04
#define NOTE_ATTRIB     0x08
#define NOTE_LINK       0x10
#define NOTE_RENAME     0x20
#define NOTE_REVOKE     0x40
#define NOTE_EXIT       0x80000000u
#define NOTE_EXITSTATUS 0x04000000u

#define EV_SET(dst, id_, filter_, flags_, fflags_, data_, user_) do { \
    struct kevent *__event = (dst); \
    __event->ident = (id_); __event->filter = (filter_); __event->flags = (flags_); \
    __event->fflags = (fflags_); __event->data = (data_); __event->udata = (user_); \
} while (0)

#define EV_SET64(dst, id_, filter_, flags_, fflags_, data_, user_, first_, second_) do { \
    struct kevent64_s *__event = (dst); \
    __event->ident = (id_); __event->filter = (filter_); __event->flags = (flags_); \
    __event->fflags = (fflags_); __event->data = (data_); __event->udata = (uint64_t)(user_); \
    __event->ext[0] = (first_); __event->ext[1] = (second_); \
} while (0)

#ifdef __cplusplus
extern "C" {
#endif
int kqueue(void);
int kevent(int, const struct kevent *, int, struct kevent *, int, const struct timespec *);
int kevent64(int, const struct kevent64_s *, int, struct kevent64_s *, int, unsigned int, const struct timespec *);
#ifdef __cplusplus
}
#endif
#endif
