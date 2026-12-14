#ifndef ALCHEMY_COPYFILE_H
#define ALCHEMY_COPYFILE_H
#include <stdint.h>
typedef void* copyfile_state_t;
typedef unsigned int copyfile_flags_t;
#define COPYFILE_ACL (1U << 0)
#define COPYFILE_STAT (1U << 1)
#define COPYFILE_XATTR (1U << 2)
#define COPYFILE_DATA (1U << 3)
#define COPYFILE_METADATA (COPYFILE_ACL | COPYFILE_STAT | COPYFILE_XATTR)
#define COPYFILE_ALL (COPYFILE_METADATA | COPYFILE_DATA)
#define COPYFILE_CHECK (1U << 16)
#define COPYFILE_EXCL (1U << 17)
#define COPYFILE_NOFOLLOW_SRC (1U << 18)
#define COPYFILE_STATE_SRC_FD 1
#define COPYFILE_STATE_SRC_FILENAME 2
#define COPYFILE_STATE_DST_FD 3
#define COPYFILE_STATE_DST_FILENAME 4
#define COPYFILE_STATE_COPIED 8
#define COPYFILE_STATE_WAS_CLONED 10
#ifdef __cplusplus
extern "C" {
#endif
copyfile_state_t copyfile_state_alloc(void);
int copyfile_state_free(copyfile_state_t);
int copyfile_state_get(copyfile_state_t, uint32_t, void *);
int copyfile_state_set(copyfile_state_t, uint32_t, const void *);
int copyfile(const char *, const char *, copyfile_state_t, copyfile_flags_t);
int fcopyfile(int, int, copyfile_state_t, copyfile_flags_t);
#ifdef __cplusplus
}
#endif
#endif
