#ifndef ALCHEMY_CFSET_H
#define ALCHEMY_CFSET_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef const struct __CFSet *CFSetRef;
typedef struct __CFSet *CFMutableSetRef;
typedef CFArrayRetainCallBack CFSetRetainCallBack;
typedef CFArrayReleaseCallBack CFSetReleaseCallBack;
typedef CFArrayCopyDescriptionCallBack CFSetCopyDescriptionCallBack;
typedef CFArrayEqualCallBack CFSetEqualCallBack;
typedef CFHashCode (*CFSetHashCallBack)(const void *);
typedef struct {
    CFIndex version;
    CFSetRetainCallBack retain;
    CFSetReleaseCallBack release;
    CFSetCopyDescriptionCallBack copyDescription;
    CFSetEqualCallBack equal;
    CFSetHashCallBack hash;
} CFSetCallBacks;
typedef void (*CFSetApplierFunction)(const void *, void *);
extern const CFSetCallBacks kCFTypeSetCallBacks;
CFTypeID CFSetGetTypeID(void);
CFSetRef CFSetCreate(CFAllocatorRef, const void **, CFIndex, const CFSetCallBacks *);
CFSetRef CFSetCreateCopy(CFAllocatorRef, CFSetRef);
CFMutableSetRef CFSetCreateMutable(CFAllocatorRef, CFIndex, const CFSetCallBacks *);
CFMutableSetRef CFSetCreateMutableCopy(CFAllocatorRef, CFIndex, CFSetRef);
CFIndex CFSetGetCount(CFSetRef);
CFIndex CFSetGetCountOfValue(CFSetRef, const void *);
Boolean CFSetContainsValue(CFSetRef, const void *);
const void *CFSetGetValue(CFSetRef, const void *);
Boolean CFSetGetValueIfPresent(CFSetRef, const void *, const void **);
void CFSetGetValues(CFSetRef, const void **);
void CFSetApplyFunction(CFSetRef, CFSetApplierFunction, void *);
void CFSetAddValue(CFMutableSetRef, const void *);
void CFSetSetValue(CFMutableSetRef, const void *);
void CFSetReplaceValue(CFMutableSetRef, const void *);
void CFSetRemoveValue(CFMutableSetRef, const void *);
void CFSetRemoveAllValues(CFMutableSetRef);
#ifdef __cplusplus
}
#endif
#endif
