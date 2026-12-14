#ifndef ALCHEMY_XPC_PRIVATE_H
#define ALCHEMY_XPC_PRIVATE_H
#include <xpc/xpc.h>
#ifdef __cplusplus
extern "C" {
#endif

/* XML or binary plist bytes. The caller releases the returned object. */
xpc_object_t xpc_create_from_plist(const void *bytes, size_t length);

#ifdef __cplusplus
}
#endif
#endif
