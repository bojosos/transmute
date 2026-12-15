#ifndef _OBJC_LITTLE_HASHTABLE_H_
#define _OBJC_LITTLE_HASHTABLE_H_
#include <objc/objc.h>
#include <stdint.h>

#ifdef _OBJC_PRIVATE_H_
#define OBJC_HASH_AVAILABILITY
#else
#define OBJC_HASH_AVAILABILITY OBJC_OSX_DEPRECATED_OTHERS_UNAVAILABLE(10.0, 10.1, "NXHashTable is deprecated")
#endif

typedef struct {
    uintptr_t (*hash)(const void *info, const void *value);
    int (*isEqual)(const void *info, const void *a, const void *b);
    void (*free)(const void *info, void *value);
    int style;
} NXHashTablePrototype;

typedef struct {
    const NXHashTablePrototype *prototype;
    unsigned count, nbBuckets;
    void *buckets;
    const void *info;
} NXHashTable;
typedef struct { int i, j; } NXHashState;

OBJC_EXPORT NXHashTable *NXCreateHashTable(NXHashTablePrototype, unsigned, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT NXHashTable *NXCreateHashTableFromZone(NXHashTablePrototype, unsigned, const void *, void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void NXFreeHashTable(NXHashTable *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void NXEmptyHashTable(NXHashTable *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void NXResetHashTable(NXHashTable *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT BOOL NXCompareHashTables(NXHashTable *, NXHashTable *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT NXHashTable *NXCopyHashTable(NXHashTable *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT unsigned NXCountHashTable(NXHashTable *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT int NXHashMember(NXHashTable *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void *NXHashGet(NXHashTable *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void *NXHashInsert(NXHashTable *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void *NXHashInsertIfAbsent(NXHashTable *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void *NXHashRemove(NXHashTable *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT NXHashState NXInitHashState(NXHashTable *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT int NXNextHashState(NXHashTable *, NXHashState *, void **) OBJC_HASH_AVAILABILITY;

OBJC_EXPORT uintptr_t NXPtrHash(const void *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT uintptr_t NXStrHash(const void *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT int NXPtrIsEqual(const void *, const void *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT int NXStrIsEqual(const void *, const void *, const void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void NXNoEffectFree(const void *, void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT void NXReallyFree(const void *, void *) OBJC_HASH_AVAILABILITY;
OBJC_EXPORT const NXHashTablePrototype NXPtrPrototype OBJC_HASH_AVAILABILITY;
OBJC_EXPORT const NXHashTablePrototype NXStrPrototype OBJC_HASH_AVAILABILITY;
OBJC_EXPORT const NXHashTablePrototype NXPtrStructKeyPrototype OBJC_HASH_AVAILABILITY;
OBJC_EXPORT const NXHashTablePrototype NXStrStructKeyPrototype OBJC_HASH_AVAILABILITY;

#endif
