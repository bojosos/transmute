#ifndef ALCHEMY_OBJC_MAPTABLE_H
#define ALCHEMY_OBJC_MAPTABLE_H

/* Read-only access to the Objective-C debugger's class-name table. */
#include <stdint.h>

typedef struct _NXMapTable NXMapTable;
typedef struct _NXMapTablePrototype {
    unsigned (*hash)(NXMapTable *, const void *);
    int (*isEqual)(NXMapTable *, const void *, const void *);
    void (*free)(NXMapTable *, void *, void *);
    int style;
} NXMapTablePrototype;
struct _NXMapTable {
    const NXMapTablePrototype *prototype;
    unsigned count, nbBucketsMinusOne;
    void *buckets;
};
typedef struct { int index; } NXMapState;
#define NX_MAPNOTAKEY ((void *)(uintptr_t)-1)

#ifdef __cplusplus
extern "C" {
#endif
extern const NXMapTablePrototype NXStrValueMapPrototype;
unsigned NXCountMapTable(NXMapTable *table);
void *NXMapGet(NXMapTable *table, const void *key);
void *NXMapMember(NXMapTable *table, const void *key, void **value);
NXMapState NXInitMapState(NXMapTable *table);
int NXNextMapState(NXMapTable *table, NXMapState *state, const void **key, const void **value);
#ifdef __cplusplus
}
#endif
#endif
