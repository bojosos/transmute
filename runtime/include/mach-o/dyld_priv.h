#ifndef ALCHEMY_DYLD_PRIV_H
#define ALCHEMY_DYLD_PRIV_H
#include <mach-o/dyld.h>
#include <stdbool.h>
#include <uuid/uuid.h>
typedef uint32_t dyld_platform_t;
typedef struct {
    dyld_platform_t platform;
    uint32_t version;
} dyld_build_version_t;
#ifdef __cplusplus
extern "C" {
#endif
const struct mach_header *dyld_image_header_containing_address(const void *);
const char *dyld_image_path_containing_address(const void *);
const struct mach_header *_dyld_get_prog_image_header(void);
const struct mach_header *_dyld_get_dlopen_image_header(void *);
bool _dyld_get_image_uuid(const struct mach_header *, uuid_t);
dyld_platform_t dyld_get_active_platform(void);
uint32_t dyld_get_sdk_version(const struct mach_header *);
uint32_t dyld_get_min_os_version(const struct mach_header *);
uint32_t dyld_get_program_sdk_version(void);
uint32_t dyld_get_program_min_os_version(void);
bool dyld_sdk_at_least(const struct mach_header *, dyld_build_version_t);
bool dyld_minos_at_least(const struct mach_header *, dyld_build_version_t);
bool dyld_program_sdk_at_least(dyld_build_version_t);
bool dyld_program_minos_at_least(dyld_build_version_t);
#if defined(__BLOCKS__)
void dyld_get_image_versions(const struct mach_header *, void (^)(dyld_platform_t, uint32_t, uint32_t));
#endif
#ifdef __cplusplus
}
#endif
#endif
