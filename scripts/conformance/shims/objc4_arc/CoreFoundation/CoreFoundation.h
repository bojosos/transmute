/* Declarations used by the objc4 layout and reference-counting tests. */
#pragma once
typedef const void *CFTypeRef;
typedef long CFIndex;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef struct __CFString *CFMutableStringRef;
extern const CFAllocatorRef kCFAllocatorDefault;
enum { kCFStringEncodingASCII = 0x0600 };

CFIndex CFGetRetainCount(CFTypeRef object);
CFMutableStringRef CFStringCreateMutable(CFAllocatorRef allocator, CFIndex maxLength);
void CFStringAppendCString(CFMutableStringRef string, const char *text, unsigned int encoding);
