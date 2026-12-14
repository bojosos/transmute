#ifndef ALCHEMY_OBJC_GDB_H
#define ALCHEMY_OBJC_GDB_H
#include "maptable.h"
#include "objc.h"

#ifdef __cplusplus
extern "C" {
#endif
extern NXMapTable *gdb_objc_realized_classes;
extern uintptr_t objc_debug_realized_class_generation_count;
extern const uintptr_t objc_debug_class_rw_data_mask;
const char *objc_debug_class_getNameRaw(Class cls);
Class *objc_copyRealizedClassList(unsigned int *outCount);
#ifdef __cplusplus
}
#endif
#endif
