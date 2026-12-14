#ifndef ALCHEMY_MALLOC_MALLOC_H
#define ALCHEMY_MALLOC_MALLOC_H
/* Darwin malloc zone declarations shared by the SDK and the Swift overlay. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct _malloc_zone_t malloc_zone_t;
typedef unsigned long long malloc_type_id_t;
typedef uint64_t malloc_zone_malloc_options_t;
#define MALLOC_ZONE_MALLOC_DEFAULT_ALIGN __SIZEOF_POINTER__
#define MALLOC_ZONE_MALLOC_OPTION_NONE UINT64_C(0)
#define MALLOC_ZONE_MALLOC_OPTION_CLEAR UINT64_C(1)
#define MALLOC_ZONE_MALLOC_OPTION_CANONICAL_TAG UINT64_C(2)

size_t malloc_size(const void* ptr);
size_t malloc_good_size(size_t size);
malloc_zone_t* malloc_default_zone(void);
malloc_zone_t* malloc_zone_from_ptr(const void* ptr);
const char* malloc_get_zone_name(malloc_zone_t* zone);
size_t malloc_zone_pressure_relief(malloc_zone_t* zone, size_t goal);
void* malloc_zone_malloc(malloc_zone_t* zone, size_t size);
void* malloc_zone_calloc(malloc_zone_t* zone, size_t count, size_t size);
void* malloc_zone_valloc(malloc_zone_t* zone, size_t size);
void* malloc_zone_realloc(malloc_zone_t* zone, void* ptr, size_t size);
void* malloc_zone_memalign(malloc_zone_t* zone, size_t alignment, size_t size);
void* malloc_zone_malloc_with_options(malloc_zone_t* zone, size_t alignment, size_t size,
                                      malloc_zone_malloc_options_t options);
void* malloc_type_zone_malloc_with_options(malloc_zone_t* zone, size_t alignment, size_t size,
                                           malloc_type_id_t type_id, malloc_zone_malloc_options_t options);
void malloc_zone_free(malloc_zone_t* zone, void* ptr);
#ifdef __cplusplus
}
#endif
#endif
