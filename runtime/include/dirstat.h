#ifndef ALCHEMY_DIRSTAT_H
#define ALCHEMY_DIRSTAT_H

#include <sys/types.h>
#include <stdint.h>

#define DIRSTAT_FAST_ONLY      0x1
#define DIRSTAT_FORCE_FALLBACK 0x2

struct dirstat {
    off_t total_size;
    uint64_t descendants;
};

#ifdef __cplusplus
extern "C" {
#endif
int dirstat_np(const char *, int, struct dirstat *, size_t);
int dirstatat_np(int, const char *, int, struct dirstat *, size_t);
#ifdef __cplusplus
}
#endif
#endif
