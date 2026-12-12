#import <Foundation/NSPointerFunctions.h>
#import <Foundation/NSHashTable.h>
#import <Foundation/NSMapTable.h>
#import <Foundation/NSPointerArray.h>
#import <Foundation/NSCache.h>
#include <stdio.h>

static int tables(void) {
    NSMutableString *key = [NSMutableString stringWithString:@"key"];
    NSHashTable<NSString *> *members = [NSHashTable hashTableWithOptions:NSHashTableStrongMemory];
    [members addObject:key];
    [members addObject:@"key"];
    if (members.count != 1 || [members member:@"key"] != key) return 1;
    NSHashTable *identities = [NSHashTable hashTableWithOptions:NSHashTableObjectPointerPersonality];
    [identities addObject:key];
    [identities addObject:@"key"];
    if (identities.count != 2) return 2;
    [identities removeObject:key];
    if ([identities containsObject:key] || ![identities containsObject:@"key"]) return 3;
    [members removeObject:@"key"];
    if (members.anyObject || members.count) return 4;
    NSHashTable *other = [NSHashTable hashTableWithOptions:NSHashTableStrongMemory];
    [members addObject:@"left"];
    [other addObject:@"right"];
    [members unionHashTable:other];
    if (members.count != 2 || ![members.setRepresentation containsObject:@"right"]) return 17;
    NSHashTable *saved = [[members copy] autorelease];
    [members intersectHashTable:other];
    if (members.count != 1 || ![members containsObject:@"right"]) return 18;
    [saved minusHashTable:members];
    if (saved.count != 1 || ![[[saved objectEnumerator] nextObject] isEqual:@"left"]) return 19;

    NSMapTable<NSString *, NSNumber *> *map =
        [NSMapTable mapTableWithKeyOptions:NSMapTableCopyIn valueOptions:NSMapTableStrongMemory];
    [map setObject:@1 forKey:key];
    [key appendString:@"!"];
    if ([map objectForKey:key] || ![[map objectForKey:@"key"] isEqual:@1]) return 5;
    [map setObject:@2 forKey:@"key"];
    [map setObject:@3 forKey:@"other"];
    int total = 0;
    for (NSString *name in map) total += [[map objectForKey:name] intValue];
    if (total != 5 || map.count != 2) return 6;
    NSDictionary *snapshot = [map dictionaryRepresentation];
    [map removeObjectForKey:@"other"];
    [map removeObjectForKey:@"other"];
    if (map.count != 1 || [map objectForKey:@"other"] || snapshot.count != 2) return 7;
    [map removeAllObjects];
    return map.count || [[map keyEnumerator] nextObject] ? 8 : 0;
}

static int pointers(void) {
    int first, second;
    NSPointerArray *raw = [NSPointerArray pointerArrayWithOptions:
        NSPointerFunctionsOpaqueMemory | NSPointerFunctionsOpaquePersonality];
    raw.count = 2;
    [raw replacePointerAtIndex:1 withPointer:&second];
    [raw insertPointer:&first atIndex:1];
    if (raw.count != 3 || [raw pointerAtIndex:0] || [raw pointerAtIndex:1] != &first) return 9;
    [raw compact];
    NSPointerArray *snapshot = [[raw copy] autorelease];
    [raw removePointerAtIndex:0];
    if (raw.count != 1 || [raw pointerAtIndex:0] != &second ||
        snapshot.count != 2 || [snapshot pointerAtIndex:0] != &first) return 10;

    NSHashTable *weakSet = [NSHashTable weakObjectsHashTable];
    NSMapTable *weakMap = [NSMapTable strongToWeakObjectsMapTable];
    NSMapTable *weakKeys = [NSMapTable weakToStrongObjectsMapTable];
    NSPointerArray *weakArray = [NSPointerArray weakObjectsPointerArray];
    @autoreleasepool {
        NSObject *object = [NSObject new];
        [weakSet addObject:object];
        [weakMap setObject:object forKey:@"item"];
        [weakKeys setObject:@"retained" forKey:object];
        [weakArray addPointer:object];
        if (![weakSet containsObject:object] || [weakMap objectForKey:@"item"] != object ||
            [weakArray pointerAtIndex:0] != object) return 11;
        [object release];
    }
    if (weakSet.count || weakMap.count || weakKeys.count || weakArray.count != 1 || [weakArray pointerAtIndex:0]) return 12;
    [weakArray compact];
    return weakArray.count ? 13 : 0;
}

static int cache_entries(void) {
    NSCache<NSString *, NSString *> *cache = [[NSCache new] autorelease];
    cache.name = @"documents";
    cache.countLimit = 3;
    [cache setObject:@"v1" forKey:@"a" cost:3];
    [cache setObject:@"v2" forKey:[NSMutableString stringWithString:@"a"]];
    [cache setObject:@"b" forKey:@"b"];
    if (![cache.name isEqualToString:@"documents"] || ![[cache objectForKey:@"a"] isEqualToString:@"v2"]) return 14;
    [cache removeObjectForKey:@"a"];
    if ([cache objectForKey:@"a"] || ![cache objectForKey:@"b"]) return 15;
    [cache removeAllObjects];
    return [cache objectForKey:@"b"] ? 16 : 0;
}

int main(void) {
    @autoreleasepool {
        int status = tables();
        if (!status) status = pointers();
        if (!status) status = cache_entries();
        if (status) return status;
    }
    puts("SDK pointers passed");
    return 0;
}
