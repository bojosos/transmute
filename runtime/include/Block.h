#ifndef ALCHEMY_BLOCK_H
#define ALCHEMY_BLOCK_H
#ifdef __cplusplus
extern "C" {
#endif
void *_Block_copy(const void *block);
void _Block_release(const void *block);
void _Block_object_assign(void *destination, const void *value, int flags);
void _Block_object_dispose(const void *value, int flags);
extern void *_NSConcreteGlobalBlock[32], *_NSConcreteStackBlock[32];
#ifdef __cplusplus
}
#endif
#if !__has_feature(objc_arc)
#define Block_copy(...) ((__typeof__(__VA_ARGS__))_Block_copy((const void *)(__VA_ARGS__)))
#define Block_release(...) _Block_release((const void *)(__VA_ARGS__))
#endif
#endif
