#ifndef ALCHEMY_COMMON_DIGEST_H
#define ALCHEMY_COMMON_DIGEST_H
#include <stdint.h>

typedef uint32_t CC_LONG;
typedef uint64_t CC_LONG64;
#define CC_MD5_DIGEST_LENGTH 16
#define CC_SHA1_DIGEST_LENGTH 20
#define CC_SHA224_DIGEST_LENGTH 28
#define CC_SHA256_DIGEST_LENGTH 32
#define CC_SHA384_DIGEST_LENGTH 48
#define CC_SHA512_DIGEST_LENGTH 64
#define CC_MD5_BLOCK_BYTES 64
#define CC_SHA1_BLOCK_BYTES 64
#define CC_SHA224_BLOCK_BYTES 64
#define CC_SHA256_BLOCK_BYTES 64
#define CC_SHA384_BLOCK_BYTES 128
#define CC_SHA512_BLOCK_BYTES 128

/* Copyable, caller-owned state. Match the size and alignment of each
 * Darwin context. Only the Alchemy provider interprets its contents. */
typedef struct { CC_LONG storage[23]; } CC_MD5_CTX;
typedef struct { CC_LONG storage[24]; } CC_SHA1_CTX;
typedef struct { CC_LONG storage[26]; } CC_SHA256_CTX;
typedef struct { CC_LONG64 storage[26]; } CC_SHA512_CTX;

#ifdef __cplusplus
extern "C" {
#endif
#define ALCHEMY_DIGEST_API(name, context) \
    int name##_Init(context *); \
    int name##_Update(context *, const void *, CC_LONG); \
    int name##_Final(unsigned char *, context *); \
    unsigned char *name(const void *, CC_LONG, unsigned char *)
ALCHEMY_DIGEST_API(CC_MD5, CC_MD5_CTX);
ALCHEMY_DIGEST_API(CC_SHA1, CC_SHA1_CTX);
ALCHEMY_DIGEST_API(CC_SHA224, CC_SHA256_CTX);
ALCHEMY_DIGEST_API(CC_SHA256, CC_SHA256_CTX);
ALCHEMY_DIGEST_API(CC_SHA384, CC_SHA512_CTX);
ALCHEMY_DIGEST_API(CC_SHA512, CC_SHA512_CTX);
#undef ALCHEMY_DIGEST_API
#ifdef __cplusplus
}
#endif
#endif
