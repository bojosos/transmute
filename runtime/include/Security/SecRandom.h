#ifndef ALCHEMY_SEC_RANDOM_H
#define ALCHEMY_SEC_RANDOM_H
#include <stddef.h>
#include "SecBase.h"
typedef const struct __SecRandom *SecRandomRef;
#ifdef __cplusplus
extern "C" {
#endif
extern const SecRandomRef kSecRandomDefault;
int SecRandomCopyBytes(SecRandomRef, size_t, void *);
#ifdef __cplusplus
}
#endif
#endif
