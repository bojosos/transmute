#include <objc/hashtable.h>
#include <objc/hashtable2.h>
#include <malloc/malloc.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

_Static_assert(sizeof(NXHashTablePrototype) == 32 && offsetof(NXHashTablePrototype, style) == 24, "prototype ABI");
_Static_assert(sizeof(NXHashTable) == 32 && offsetof(NXHashTable, info) == 24, "hash table ABI");
_Static_assert(sizeof(NXHashState) == 8, "hash iterator ABI");

struct Entry { const char *name; unsigned index; };
struct Probe { NXHashTable *table; unsigned hashes, comparisons, disposals, released, invalid; };

static uintptr_t collide(const void *info, const void *value) {
    struct Probe *probe = (struct Probe *)info;
    ++probe->hashes;
    if (!value || NXCountHashTable(probe->table) != probe->table->count) probe->invalid = 1;
    return 17;
}

static int equal_key(const void *info, const void *left, const void *right) {
    struct Probe *probe = (struct Probe *)info;
    ++probe->comparisons;
    return NXStrIsEqual(NULL, ((const struct Entry *)left)->name, ((const struct Entry *)right)->name);
}

static void record_free(const void *info, void *value) {
    struct Probe *probe = (struct Probe *)info;
    ++probe->disposals;
    probe->released |= 1U << ((struct Entry *)value)->index;
}

static int custom_table(void) {
    struct Entry entries[] = {{"a", 0}, {"b", 1}, {"c", 2}, {"d", 3}, {"e", 4}, {"b", 5}};
    struct Probe probe = {0};
    NXHashTablePrototype callbacks = {collide, equal_key, record_free, 0};
    NXHashTable *table = NXCreateHashTableFromZone(callbacks, 1, &probe, NULL);
    if (!table || !table->buckets || table->info != &probe || table->count ||
        table->prototype->hash != collide || malloc_size(table) < sizeof(*table)) return 1;
    probe.table = table;
    const unsigned original = table->nbBuckets;
    for (unsigned i = 0; i < 5; ++i)
        if (NXHashInsertIfAbsent(table, entries + i) != entries + i) return 2;
    if (NXCountHashTable(table) != 5 || table->nbBuckets <= original ||
        NXHashInsertIfAbsent(table, entries + 5) != entries + 1 ||
        NXHashInsert(table, entries + 5) != entries + 1 ||
        NXHashGet(table, entries + 1) != entries + 5 || table->count != 5 || probe.disposals) return 3;
    NXHashTable *copy = NXCopyHashTable(table);
    if (!copy || copy == table || copy->buckets == table->buckets || copy->prototype != table->prototype ||
        !NXCompareHashTables(copy, table) || NXHashGet(copy, entries) != entries) return 4;
    if (NXHashRemove(table, entries + 1) != entries + 5 || NXHashMember(table, entries + 1) ||
        NXCompareHashTables(copy, table) || probe.disposals) return 5;
    NXEmptyHashTable(copy);
    if (NXCountHashTable(copy) || probe.disposals) return 6;
    NXFreeHashTable(copy);
    NXHashState state = NXInitHashState(table);
    unsigned seen = 0;
    void *item;
    while (NXNextHashState(table, &state, &item)) {
        const unsigned bit = 1U << ((struct Entry *)item)->index;
        if (seen & bit) return 7;
        seen |= bit;
    }
    if (seen != 0x1d || !probe.hashes || !probe.comparisons || probe.invalid) return 8;
    const unsigned grown = table->nbBuckets;
    NXResetHashTable(table);
    if (table->nbBuckets != grown || table->count || probe.released != seen || probe.disposals != 4) return 9;
    if (NXHashInsert(table, entries + 1)) return 10;
    NXFreeHashTable(table);
    return probe.disposals == 5 && probe.released == 0x1f ? 0 : 11;
}

int main(void) {
    const int custom = custom_table();
    if (custom) return custom;
    NXHashTablePrototype defaults = {0};
    NXHashTable *table = NXCreateHashTable(defaults, 0, NULL);
    if (!table || table->prototype->hash != NXPtrHash || table->prototype->isEqual != NXPtrIsEqual ||
        table->prototype->free != NXNoEffectFree || NXPtrPrototype.hash(NULL, table) != NXPtrHash(NULL, table)) return 12;
    if (NXHashInsert(table, NULL) || !NXHashMember(table, NULL) || NXCountHashTable(table) != 1) return 13;
    NXFreeHashTable(table);
    defaults.style = 1;
    if (NXCreateHashTable(defaults, 0, NULL)) return 14;
    char first[] = "same", second[] = "same";
    table = NXCreateHashTable(NXStrPrototype, 0, NULL);
    if (!table || NXStrHash(NULL, "abcdef") != 0x64630404U || NXStrHash(NULL, NULL) ||
        !NXStrIsEqual(NULL, NULL, "") || NXHashInsert(table, first) || NXHashGet(table, second) != first) return 15;
    NXFreeHashTable(table);
    struct Entry *owned = malloc(sizeof(*owned));
    if (!owned) return 16;
    *owned = (struct Entry){first, 1};
    const struct Entry query = {second, 2};
    table = NXCreateHashTable(NXPtrStructKeyPrototype, 1, NULL);
    if (!table || NXHashInsert(table, owned) || NXHashMember(table, &query) || NXHashRemove(table, owned) != owned) return 17;
    NXFreeHashTable(table);
    table = NXCreateHashTable(NXStrStructKeyPrototype, 1, NULL);
    if (!table || table->prototype->free != NXReallyFree || NXHashInsert(table, owned) ||
        NXHashGet(table, &query) != owned) return 18;
    NXFreeHashTable(table);
    puts("SDK Objective-C hash tables passed");
    return 0;
}
