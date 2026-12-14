#ifndef ALCHEMY_OS_VARIANT_PRIVATE_H
#define ALCHEMY_OS_VARIANT_PRIVATE_H
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

bool os_variant_has_internal_content(const char *subsystem);
bool os_variant_has_internal_diagnostics(const char *subsystem);
bool os_variant_has_internal_ui(const char *subsystem);
bool os_variant_allows_internal_security_policies(const char *subsystem);
bool os_variant_allows_security_research(const char *subsystem);
bool os_variant_has_factory_content(const char *subsystem);
bool os_variant_is_darwinos(const char *subsystem);
bool os_variant_is_basesystem(const char *subsystem);
bool os_variant_is_recovery(const char *subsystem);
bool os_variant_uses_ephemeral_storage(const char *subsystem);
bool os_variant_check(const char *subsystem, const char *variant);
/* The caller owns the returned, space-separated list and frees it with free(). */
char *os_variant_copy_description(const char *subsystem);

#ifdef __cplusplus
}
#endif
#endif
