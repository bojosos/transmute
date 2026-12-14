#ifndef ALCHEMY_SUBSYSTEM_H
#define ALCHEMY_SUBSYSTEM_H
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif
/* A missing path is retried under the process's subsystem roots.
 * open_with_subsystem does not accept O_CREAT. */
int open_with_subsystem(const char *, int);
int stat_with_subsystem(const char *, struct stat *);
#ifdef __cplusplus
}
#endif
#endif
