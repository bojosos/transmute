/* Declarations used by the objc4 layout and reference-counting tests. */
#pragma once
#include <dispatch/dispatch.h>
typedef const void *CFTypeRef;
typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef const struct __CFNumber *CFNumberRef;
enum { kCFNumberIntType = 9 };
typedef const struct __CFAllocator *CFAllocatorRef;
typedef struct __CFString *CFMutableStringRef;
extern const CFAllocatorRef kCFAllocatorDefault;
enum { kCFStringEncodingASCII = 0x0600 };

CFIndex CFGetRetainCount(CFTypeRef object);
CFTypeRef CFRetain(CFTypeRef object);
void CFRelease(CFTypeRef object);
CFTypeID CFGetTypeID(CFTypeRef object);
CFTypeID CFNumberGetTypeID(void);
unsigned char CFNumberGetValue(CFNumberRef number, CFIndex type, void *result);
void CFRunLoopRun(void);
CFMutableStringRef CFStringCreateMutable(CFAllocatorRef allocator, CFIndex maxLength);
void CFStringAppendCString(CFMutableStringRef string, const char *text, unsigned int encoding);
