#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/dyld_priv.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread_stack_pcs.h>

_Static_assert(sizeof(struct image_offset) == 20, "Darwin compact image offset");
static unsigned versions;

__attribute__((noinline, disable_tail_calls))
static int inspect_frames(void) {
    void *pcs[8] = {0};
    int n = backtrace(pcs, 8);
    if (n < 2 || n > 8 || pcs[1] != __builtin_return_address(0)) return 1;
    struct dl_info info;
    if (!dladdr(pcs[0], &info) || info.dli_saddr != (void *)&inspect_frames ||
        !info.dli_sname || strcmp(info.dli_sname, "inspect_frames")) return 2;
    const struct mach_header *mh = dyld_image_header_containing_address(pcs[0]);
    if (!mh || mh != info.dli_fbase || mh != _dyld_get_image_header(0) ||
        dyld_image_header_containing_address(pcs) || dyld_get_active_platform() != 1) return 3;
    dyld_get_image_versions(mh, ^(dyld_platform_t platform, uint32_t sdk, uint32_t minimum) {
        if (platform == 1 && minimum == (11U << 16) && (!sdk || sdk >= minimum)) ++versions;
    });
    if (versions != 1) return 4;
    struct image_offset offset;
    uuid_t uuid;
    if (!_dyld_get_image_uuid(mh, uuid) || uuid_is_null(uuid)) return 5;
    backtrace_image_offsets(pcs, &offset, 1);
    if (uuid_compare(uuid, offset.uuid) || offset.offset != (uintptr_t)pcs[0] - (uintptr_t)mh) return 6;
    char **names = backtrace_symbols(pcs, n);
    if (!names || !strstr(names[0], "inspect_frames")) return 7;
    free(names);
    uint32_t task = 99;
    if (backtrace_async(pcs, 8, &task) < 2 || task || pcs[1] != __builtin_return_address(0)) return 8;
    vm_address_t stack[4] = {0, 0, 0, 0x1234};
    unsigned frames = 99;
    if (thread_stack_pcs(stack, 3, &frames) || frames != 3 || stack[3] != 0x1234 ||
        stack[2] != (uintptr_t)__builtin_return_address(0)) return 9;
    if (thread_stack_async_pcs(stack, 0, &frames) || frames != 0) return 10;
    if (backtrace_from_fp(__builtin_frame_address(0), pcs, 1) != 1 ||
        pcs[0] != __builtin_return_address(0)) return 11;
    return 0;
}

int main(void) {
    int result = inspect_frames();
    if (result) return result;
    puts("SDK stack walk passed");
    return 0;
}
