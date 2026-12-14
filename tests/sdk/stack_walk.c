#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/dyld_priv.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread_stack_pcs.h>

_Static_assert(sizeof(struct image_offset) == 20, "Darwin compact image offset");
_Static_assert(sizeof(dyld_build_version_t) == 8, "Darwin version queries take one register");
static unsigned versions;

__attribute__((noinline, disable_tail_calls))
static int inspect_saved_frame(unsigned level, void *saved) {
    enum { save_at = 2, trace_at = 5, skipped = trace_at - save_at + 1 };
    if (level == save_at) saved = __builtin_frame_address(0);
    if (level < trace_at) return inspect_saved_frame(level + 1, saved);
    void *all[32], *suffix[32];
    int total = backtrace(all, 32);
    int count = backtrace_from_fp(saved, suffix, 32);
    // Each saved LR identifies the caller. Include every recursive call,
    // with the same bottom of stack as the ordinary trace.
    if (total <= skipped || total == 32 || count != total - skipped) return 12;
    for (int i = 0; i < count; ++i)
        if (suffix[i] != all[i + skipped]) return 13;
    if (backtrace_from_fp(NULL, suffix, 32) != total || suffix[1] != all[1]) return 14;
    return 0;
}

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
    // Both the SDK and minimum version passed to ld64.lld are 11.0.
    // Neither query should report the running system's version instead.
    const dyld_build_version_t current = {1, 11U << 16}, later = {1, (11U << 16) + 1};
    const dyld_build_version_t other = {2, 1}, fall2020 = {UINT32_MAX, 0x07e40901};
    const dyld_build_version_t spring2021 = {UINT32_MAX, 0x07e50301};
    if (mh != _dyld_get_prog_image_header() ||
        dyld_get_program_sdk_version() != current.version || dyld_get_sdk_version(mh) != current.version ||
        dyld_get_program_min_os_version() != current.version || dyld_get_min_os_version(mh) != current.version)
        return 15;
    if (!dyld_program_sdk_at_least(current) || !dyld_program_minos_at_least(current) ||
        dyld_program_sdk_at_least(later) || dyld_program_minos_at_least(other) ||
        !dyld_program_sdk_at_least(fall2020) || dyld_program_sdk_at_least(spring2021)) return 16;
    if (!dyld_sdk_at_least(mh, current) || !dyld_minos_at_least(mh, fall2020) ||
        dyld_sdk_at_least(mh, other) || dyld_minos_at_least(mh, later) ||
        dyld_sdk_at_least((const struct mach_header *)pcs[0], current) || dyld_get_sdk_version(NULL)) return 17;
    const char *path = dyld_image_path_containing_address(pcs[0]);
    if (!path || !info.dli_fname || strcmp(path, info.dli_fname) || dyld_image_path_containing_address(pcs)) return 18;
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
    result = inspect_saved_frame(0, NULL);
    if (result) return result;
    puts("SDK stack walk passed");
    return 0;
}
