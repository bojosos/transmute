#ifndef ALCHEMY_SPAWN_PRIVATE_H
#define ALCHEMY_SPAWN_PRIVATE_H
#include <spawn.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Set a colon-separated list of subsystem roots. NULL clears the override. */
int posix_spawnattr_set_subsystem_root_path_np(posix_spawnattr_t *, char *);
#ifdef __cplusplus
}
#endif
#endif
