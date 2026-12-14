#ifndef ALCHEMY_DYLD_PRIV_H
#define ALCHEMY_DYLD_PRIV_H
#include <mach-o/dyld.h>
#include <stdbool.h>
#include <uuid/uuid.h>
typedef uint32_t dyld_platform_t;
#ifdef __cplusplus
extern "C" {
#endif
const struct mach_header *dyld_image_header_containing_address(const void *);
const struct mach_header *_dyld_get_dlopen_image_header(void *);
bool _dyld_get_image_uuid(const struct mach_header *, uuid_t);
dyld_platform_t dyld_get_active_platform(void);
#if defined(__BLOCKS__)
void dyld_get_image_versions(const struct mach_header *, void (^)(dyld_platform_t, uint32_t, uint32_t));
#endif
#ifdef __cplusplus
}
#endif
#endif
