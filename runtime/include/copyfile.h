#ifndef ALCHEMY_COPYFILE_H
#define ALCHEMY_COPYFILE_H
typedef void* copyfile_state_t;
typedef unsigned int copyfile_flags_t;
#define COPYFILE_ACL (1U << 0)
#define COPYFILE_STAT (1U << 1)
#define COPYFILE_XATTR (1U << 2)
#define COPYFILE_DATA (1U << 3)
#define COPYFILE_METADATA (COPYFILE_ACL | COPYFILE_STAT | COPYFILE_XATTR)
#define COPYFILE_CHECK (1U << 16)
#define COPYFILE_EXCL (1U << 17)
#define COPYFILE_NOFOLLOW_SRC (1U << 18)
#ifdef __cplusplus
extern "C" {
#endif
copyfile_state_t copyfile_state_alloc(void);
int copyfile_state_free(copyfile_state_t);
int copyfile(const char *, const char *, copyfile_state_t, copyfile_flags_t);
int fcopyfile(int, int, copyfile_state_t, copyfile_flags_t);
#ifdef __cplusplus
}
#endif
#endif
