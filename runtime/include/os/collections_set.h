#ifndef ALCHEMY_OS_COLLECTIONS_SET_H
#define ALCHEMY_OS_COLLECTIONS_SET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OS_SET_CONFIG_S_VERSION 1
typedef struct os_set_config_s {
    const char *name;
    uint32_t initial_size;
} os_set_config_t;

#if __SIZEOF_POINTER__ == 8
#define OPAQUE_SET_SIZE 3
#else
#define OPAQUE_SET_SIZE 4
#endif

typedef struct _os_opaque_32_ptr_set_s  { void *data[OPAQUE_SET_SIZE]; } os_set_32_ptr_t;
typedef struct _os_opaque_64_ptr_set_s  { void *data[OPAQUE_SET_SIZE]; } os_set_64_ptr_t;
typedef struct _os_opaque_str_ptr_set_s { void *data[OPAQUE_SET_SIZE]; } os_set_str_ptr_t;

#ifdef __cplusplus
#define ALCHEMY_SET_EXPORT extern "C"
#define ALCHEMY_SET_INLINE static inline
#else
#define ALCHEMY_SET_EXPORT extern
#define ALCHEMY_SET_INLINE static inline __attribute__((overloadable))
#endif

#ifdef __BLOCKS__
#define ALCHEMY_SET_VISITORS(prefix, key_type) \
    typedef bool (^prefix##_payload_handler_t)(key_type *); \
    ALCHEMY_SET_EXPORT void prefix##_foreach(prefix##_t *, __attribute__((noescape)) prefix##_payload_handler_t); \
    ALCHEMY_SET_EXPORT void prefix##_clear(prefix##_t *, __attribute__((noescape)) prefix##_payload_handler_t); \
    ALCHEMY_SET_INLINE void os_set_foreach(prefix##_t *set, __attribute__((noescape)) prefix##_payload_handler_t visit) { \
        prefix##_foreach(set, visit); \
    } \
    ALCHEMY_SET_INLINE void os_set_clear(prefix##_t *set, __attribute__((noescape)) prefix##_payload_handler_t visit) { \
        prefix##_clear(set, visit); \
    }
#else
#define ALCHEMY_SET_VISITORS(prefix, key_type)
#endif

/* Insert and callbacks use the caller's pointer. Lookup and deletion take its value. */
#define ALCHEMY_SET_API(prefix, key_type) \
    ALCHEMY_SET_EXPORT void prefix##_init(prefix##_t *, os_set_config_t *, int); \
    ALCHEMY_SET_EXPORT void prefix##_destroy(prefix##_t *); \
    ALCHEMY_SET_EXPORT size_t prefix##_count(prefix##_t *); \
    ALCHEMY_SET_EXPORT void prefix##_insert(prefix##_t *, key_type *); \
    ALCHEMY_SET_EXPORT void *prefix##_find(prefix##_t *, key_type); \
    ALCHEMY_SET_EXPORT void *prefix##_delete(prefix##_t *, key_type); \
    ALCHEMY_SET_INLINE void os_set_init(prefix##_t *set, os_set_config_t *config) { \
        prefix##_init(set, config, OS_SET_CONFIG_S_VERSION); \
    } \
    ALCHEMY_SET_INLINE void os_set_destroy(prefix##_t *set) { prefix##_destroy(set); } \
    ALCHEMY_SET_INLINE size_t os_set_count(prefix##_t *set) { return prefix##_count(set); } \
    ALCHEMY_SET_INLINE void os_set_insert(prefix##_t *set, key_type *item) { prefix##_insert(set, item); } \
    ALCHEMY_SET_INLINE void *os_set_find(prefix##_t *set, key_type key) { return prefix##_find(set, key); } \
    ALCHEMY_SET_INLINE void *os_set_delete(prefix##_t *set, key_type key) { return prefix##_delete(set, key); } \
    ALCHEMY_SET_VISITORS(prefix, key_type)

ALCHEMY_SET_API(os_set_32_ptr, uint32_t)
ALCHEMY_SET_API(os_set_64_ptr, uint64_t)
ALCHEMY_SET_API(os_set_str_ptr, const char *)

#undef ALCHEMY_SET_API
#undef ALCHEMY_SET_VISITORS
#undef ALCHEMY_SET_INLINE
#undef ALCHEMY_SET_EXPORT
#endif
