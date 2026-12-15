#ifndef _OBJC_AUTO_H_
#define _OBJC_AUTO_H_
#include <objc/runtime.h>

/* The arm64 ABI has no Objective-C garbage collector. Legacy clients can
   still query that state and use the non-collecting memory operations. */
#if defined(OBJC_SILENCE_GC_DEPRECATIONS) && OBJC_SILENCE_GC_DEPRECATIONS
#define OBJC_GC_DEPRECATED(message)
#else
#define OBJC_GC_DEPRECATED(message) OBJC_DEPRECATED(message)
#endif

enum {
    OBJC_RATIO_COLLECTION = 0, OBJC_GENERATIONAL_COLLECTION = 1,
    OBJC_FULL_COLLECTION = 2, OBJC_EXHAUSTIVE_COLLECTION = 3,
    OBJC_COLLECT_IF_NEEDED = 8, OBJC_WAIT_UNTIL_DONE = 16,
    OBJC_CLEAR_RESIDENT_STACK = 1
};

#define ALCHEMY_GC_INLINE static OBJC_INLINE __attribute__((unused)) OBJC_GC_DEPRECATED("Objective-C GC is unavailable")
ALCHEMY_GC_INLINE BOOL objc_collectingEnabled(void) { return NO; }
ALCHEMY_GC_INLINE BOOL objc_collecting_enabled(void) { return NO; }
ALCHEMY_GC_INLINE objc_zone_t objc_collectableZone(void) { return NULL; }
ALCHEMY_GC_INLINE BOOL objc_is_finalized(void *object) { (void)object; return NO; }
ALCHEMY_GC_INLINE void objc_collect(unsigned long flags) { (void)flags; }
ALCHEMY_GC_INLINE void objc_setCollectionThreshold(size_t size) { (void)size; }
ALCHEMY_GC_INLINE void objc_set_collection_threshold(size_t size) { (void)size; }
ALCHEMY_GC_INLINE void objc_setCollectionRatio(size_t ratio) { (void)ratio; }
ALCHEMY_GC_INLINE void objc_set_collection_ratio(size_t ratio) { (void)ratio; }
ALCHEMY_GC_INLINE void objc_startCollectorThread(void) {}
ALCHEMY_GC_INLINE void objc_start_collector_thread(void) {}
ALCHEMY_GC_INLINE void objc_registerThreadWithCollector(void) {}
ALCHEMY_GC_INLINE void objc_unregisterThreadWithCollector(void) {}
ALCHEMY_GC_INLINE void objc_assertRegisteredThreadWithCollector(void) {}
ALCHEMY_GC_INLINE void objc_clear_stack(unsigned long flags) { (void)flags; }
ALCHEMY_GC_INLINE void objc_finalizeOnMainThread(Class cls) { (void)cls; }
ALCHEMY_GC_INLINE void *objc_memmove_collectable(void *destination, const void *source, size_t count) {
    return __builtin_memmove(destination, source, count);
}

#if __has_feature(objc_arc)
OBJC_EXPORT id objc_allocate_object(Class cls, int extra) OBJC_ARC_UNAVAILABLE;
#else
ALCHEMY_GC_INLINE id objc_allocate_object(Class cls, int extra) {
    return class_createInstance(cls, (size_t)extra);
}
ALCHEMY_GC_INLINE id objc_assign_global(id value, id *slot) { return *slot = value; }
ALCHEMY_GC_INLINE id objc_assign_threadlocal(id value, id *slot) { return *slot = value; }
ALCHEMY_GC_INLINE id objc_assign_strongCast(id value, id *slot) { return *slot = value; }
ALCHEMY_GC_INLINE id objc_assign_weak(id value, id *slot) { return *slot = value; }
ALCHEMY_GC_INLINE id objc_read_weak(id *slot) { return *slot; }
ALCHEMY_GC_INLINE id objc_assign_ivar(id value, id object, ptrdiff_t offset) {
    return *(id *)((uintptr_t)object + (uintptr_t)offset) = value;
}

#define ALCHEMY_GC_SWAP(name, order) \
    ALCHEMY_GC_INLINE BOOL name(id oldValue, id newValue, volatile id *slot) { \
        uintptr_t expected = (uintptr_t)oldValue; \
        return __atomic_compare_exchange_n((volatile uintptr_t *)slot, &expected, (uintptr_t)newValue, \
                                           false, order, order); \
    }
ALCHEMY_GC_SWAP(objc_atomicCompareAndSwapPtr, __ATOMIC_RELAXED)
ALCHEMY_GC_SWAP(objc_atomicCompareAndSwapGlobal, __ATOMIC_RELAXED)
ALCHEMY_GC_SWAP(objc_atomicCompareAndSwapInstanceVariable, __ATOMIC_RELAXED)
ALCHEMY_GC_SWAP(objc_atomicCompareAndSwapPtrBarrier, __ATOMIC_SEQ_CST)
ALCHEMY_GC_SWAP(objc_atomicCompareAndSwapGlobalBarrier, __ATOMIC_SEQ_CST)
ALCHEMY_GC_SWAP(objc_atomicCompareAndSwapInstanceVariableBarrier, __ATOMIC_SEQ_CST)
#undef ALCHEMY_GC_SWAP
#endif
#undef ALCHEMY_GC_INLINE
#endif
