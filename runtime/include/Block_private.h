#ifndef ALCHEMY_BLOCK_PRIVATE_H
#define ALCHEMY_BLOCK_PRIVATE_H
#include <Block.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
size_t Block_size(void *block);
bool _Block_has_signature(void *block);
bool _Block_use_stret(void *block);
const char *_Block_signature(void *block);
const char *_Block_layout(void *block);
const char *_Block_extended_layout(void *block);
bool _Block_tryRetain(const void *block);
bool _Block_isDeallocating(const void *block);
#ifdef __cplusplus
}
#endif
#endif
