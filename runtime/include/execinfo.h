#ifndef ALCHEMY_EXECINFO_H
#define ALCHEMY_EXECINFO_H
#include <stddef.h>
#include <stdint.h>
#include <uuid/uuid.h>
#ifdef __cplusplus
extern "C" {
#endif
struct image_offset {
    uuid_t uuid;
    uint32_t offset;
};
int backtrace(void **, int);
int backtrace_from_fp(void *, void **, int);
size_t backtrace_async(void **, size_t, uint32_t *);
char **backtrace_symbols(void *const *, int);
void backtrace_symbols_fd(void *const *, int, int);
void backtrace_image_offsets(void *const *, struct image_offset *, int);
#ifdef __cplusplus
}
#endif
#endif
