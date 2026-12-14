#ifndef ALCHEMY_OS_BOOT_MODE_PRIVATE_H
#define ALCHEMY_OS_BOOT_MODE_PRIVATE_H
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

#define OS_BOOT_MODE_FVUNLOCK "fvunlock"
#define OS_BOOT_MODE_KCGEN "kcgen"
#define OS_BOOT_MODE_DIAGNOSTICS "diagnostics"
#define OS_BOOT_MODE_MIGRATION "migration"
#define OS_BOOT_MODE_EACS "eacs"
#define OS_BOOT_MODE_POST_UPGRADE "post-upgrade"
/* A known, normal boot returns true and a null mode. */
bool os_boot_mode_query(const char **boot_mode_out);

#ifdef __cplusplus
}
#endif
#endif
