#ifndef ALCHEMY_UCONTEXT_H
#define ALCHEMY_UCONTEXT_H
#include <sys/ucontext.h>

/* Only the X/Open layout contains storage for the saved registers. */
#ifdef _XOPEN_SOURCE
#ifdef __cplusplus
extern "C" {
#endif
int getcontext(ucontext_t *) __attribute__((returns_twice));
int setcontext(const ucontext_t *);
int swapcontext(ucontext_t *, const ucontext_t *);
void makecontext(ucontext_t *, void (*)(void), int, ...);
#ifdef __cplusplus
}
#endif
#endif
#endif
