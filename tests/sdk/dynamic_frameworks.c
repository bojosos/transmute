#include <dlfcn.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>

// Link only libSystem. A runtime lookup must see the same classes as an
// AppKit-linked program, including a class defined by a late installer.
int main(void) {
    // libuv probes the spawn extension before running build tools. It must
    // work before framework installation and remain callable afterwards.
    int (*chdir_action)(posix_spawn_file_actions_t *, const char *) =
        (int (*)(posix_spawn_file_actions_t *, const char *))dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addchdir_np");
    posix_spawn_file_actions_t actions;
    if (!chdir_action || posix_spawn_file_actions_init(&actions) || chdir_action(&actions, ".")) return 7;
    void *(*lookup)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "objc_getClass");
    if (!lookup) return 1;
    void *indicator = lookup("NSLevelIndicator");
    if (!indicator) return 2;
    void *kit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW | RTLD_LOCAL);
    if (!kit || dlsym(kit, "OBJC_CLASS_$_NSLevelIndicator") != indicator) return 3;
    if (dlsym(kit, "OBJC_CLASS_$_MissingClass") || !dlerror() || dlerror()) return 4;
    const char *(*name)(void *) = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "class_getName");
    if (!name || strcmp(name(indicator), "NSLevelIndicator") || dlclose(kit)) return 5;
    if (lookup("NSLevelIndicator") != indicator) return 6;
    if (chdir_action != (int (*)(posix_spawn_file_actions_t *, const char *))
                        dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addchdir_np")) return 9;
    if (chdir_action(&actions, "/tmp") || posix_spawn_file_actions_destroy(&actions)) return 8;
    puts("SDK dynamic frameworks passed");
    return 0;
}
