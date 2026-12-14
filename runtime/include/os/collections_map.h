#ifndef ALCHEMY_OS_COLLECTIONS_MAP_H
#define ALCHEMY_OS_COLLECTIONS_MAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OS_MAP_CONFIG_S_VERSION 1
typedef struct os_map_config_s {
    const char *name;
    uint32_t initial_size;
} os_map_config_t;

typedef struct os_map_128_key_s { uint64_t x[2]; } os_map_128_key_t;

#if __SIZEOF_POINTER__ == 8
#define OPAQUE_MAP_SIZE 3
#else
#define OPAQUE_MAP_SIZE 4
#endif

/* The handle types distinguish the overloads even when the keys have equal size. */
typedef struct _os_opaque_32_map_s  { void *data[OPAQUE_MAP_SIZE]; } os_map_32_t;
typedef struct _os_opaque_64_map_s  { void *data[OPAQUE_MAP_SIZE]; } os_map_64_t;
typedef struct _os_opaque_128_map_s { void *data[OPAQUE_MAP_SIZE]; } os_map_128_t;
typedef struct _os_opaque_str_map_s { void *data[OPAQUE_MAP_SIZE]; } os_map_str_t;

#ifdef __cplusplus
#define ALCHEMY_MAP_EXPORT extern "C"
#define ALCHEMY_MAP_INLINE static inline
#else
#define ALCHEMY_MAP_EXPORT extern
#define ALCHEMY_MAP_INLINE static inline __attribute__((overloadable))
#endif

#ifdef __BLOCKS__
#define ALCHEMY_MAP_VISITORS(prefix, key_type) \
    typedef bool (^prefix##_payload_handler_t)(key_type, void *); \
    ALCHEMY_MAP_EXPORT void prefix##_foreach(prefix##_t *, __attribute__((noescape)) prefix##_payload_handler_t); \
    ALCHEMY_MAP_EXPORT void prefix##_clear(prefix##_t *, __attribute__((noescape)) prefix##_payload_handler_t); \
    ALCHEMY_MAP_INLINE void os_map_foreach(prefix##_t *map, __attribute__((noescape)) prefix##_payload_handler_t visit) { \
        prefix##_foreach(map, visit); \
    } \
    ALCHEMY_MAP_INLINE void os_map_clear(prefix##_t *map, __attribute__((noescape)) prefix##_payload_handler_t visit) { \
        prefix##_clear(map, visit); \
    }
#else
#define ALCHEMY_MAP_VISITORS(prefix, key_type)
#endif

/* The overloads provide the config version. Only the typed names are exported. */
#define ALCHEMY_MAP_API(prefix, key_type) \
    ALCHEMY_MAP_EXPORT void prefix##_init(prefix##_t *, os_map_config_t *, int); \
    ALCHEMY_MAP_EXPORT void prefix##_destroy(prefix##_t *); \
    ALCHEMY_MAP_EXPORT size_t prefix##_count(prefix##_t *); \
    ALCHEMY_MAP_EXPORT void prefix##_insert(prefix##_t *, key_type, void *); \
    ALCHEMY_MAP_EXPORT void *prefix##_find(prefix##_t *, key_type); \
    ALCHEMY_MAP_EXPORT void *prefix##_delete(prefix##_t *, key_type); \
    ALCHEMY_MAP_INLINE void os_map_init(prefix##_t *map, os_map_config_t *config) { \
        prefix##_init(map, config, OS_MAP_CONFIG_S_VERSION); \
    } \
    ALCHEMY_MAP_INLINE void os_map_destroy(prefix##_t *map) { prefix##_destroy(map); } \
    ALCHEMY_MAP_INLINE size_t os_map_count(prefix##_t *map) { return prefix##_count(map); } \
    ALCHEMY_MAP_INLINE void os_map_insert(prefix##_t *map, key_type key, void *value) { prefix##_insert(map, key, value); } \
    ALCHEMY_MAP_INLINE void *os_map_find(prefix##_t *map, key_type key) { return prefix##_find(map, key); } \
    ALCHEMY_MAP_INLINE void *os_map_delete(prefix##_t *map, key_type key) { return prefix##_delete(map, key); } \
    ALCHEMY_MAP_VISITORS(prefix, key_type)

ALCHEMY_MAP_API(os_map_32, uint32_t)
ALCHEMY_MAP_API(os_map_64, uint64_t)
ALCHEMY_MAP_API(os_map_128, os_map_128_key_t)
ALCHEMY_MAP_API(os_map_str, const char *)

ALCHEMY_MAP_EXPORT const char *os_map_str_entry(os_map_str_t *, const char *);
ALCHEMY_MAP_INLINE const char *os_map_entry(os_map_str_t *map, const char *key) {
    return os_map_str_entry(map, key);
}

#undef ALCHEMY_MAP_API
#undef ALCHEMY_MAP_VISITORS
#undef ALCHEMY_MAP_INLINE
#undef ALCHEMY_MAP_EXPORT
#endif
