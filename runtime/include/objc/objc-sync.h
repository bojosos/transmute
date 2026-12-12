#ifndef ALCHEMY_OBJC_SYNC_H
#define ALCHEMY_OBJC_SYNC_H
#include "objc.h"

#ifdef __cplusplus
extern "C" {
#endif
enum {
    OBJC_SYNC_SUCCESS = 0,
    OBJC_SYNC_NOT_OWNING_THREAD_ERROR = -1
};
int objc_sync_enter(id object);
BOOL objc_sync_try_enter(id object);
int objc_sync_exit(id object);
#ifdef __cplusplus
}
#endif
#endif
