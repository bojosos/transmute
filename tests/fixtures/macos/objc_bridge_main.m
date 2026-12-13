#include "objc_leaf.h"
static int (*plugin_loads)(void);
static int loads_during_open;
struct mach_header;
struct _dyld_section_location_info_s;
typedef void (*AddImage)(void (*)(const struct mach_header *));
typedef void (*AddImage2)(void (*)(const struct mach_header *, struct _dyld_section_location_info_s *));
static const struct mach_header *plugin_header;
static struct _dyld_section_location_info_s *plugin_sections;
static int first, second, opening, invalid, replayed;
static void observe(const struct mach_header *header) {
    if (!header) invalid = 1;
    ++first;
    if (opening) {
        if (plugin_header || !objc_getClass("AlchemyPlugin")) invalid = 1;
        plugin_header = header;
    }
}
static void observe_sections(const struct mach_header *header, struct _dyld_section_location_info_s *sections) {
    if (!header || !sections) invalid = 1;
    ++second;
    if (opening) {
        if (plugin_header != header || first != second) invalid = 1;
        plugin_sections = sections;
    }
}
static void replay(const struct mach_header *header, struct _dyld_section_location_info_s *sections) {
    if (header == plugin_header) {
        if (sections != plugin_sections) invalid = 1;
        ++replayed;
    } else if (sections == plugin_sections) invalid = 1;
}
// This category must override the dependency's category even though the
// loader discovers the executable first.
@implementation AlchemyLeaf (ExecutableOverrides)
+ (unsigned long)categoryValue { return 2; }
@end
@interface AlchemyDerived : AlchemyLeaf
@end
@implementation AlchemyDerived
+ (void)load {
    void *scope = (void *)-2; // Darwin RTLD_DEFAULT
    AddImage add = (AddImage)dlsym(scope, "objc_addLoadImageFunc");
    AddImage2 add2 = (AddImage2)dlsym(scope, "objc_addLoadImageFunc2");
    if (!add || !add2) { invalid = 1; return; }
    add(observe);
    add2(observe_sections);
    if (!first || first != second) invalid = 1;
    // A nested dlopen publishes symbols immediately but defers both the
    // plugin class and its category's +load until this method returns.
    opening = 1;
    void *handle = dlopen("@executable_path/objc_plugin.bundle", 2);
    opening = 0;
    add2(replay);
    if (handle) plugin_loads = (int (*)(void))dlsym(handle, "alchemy_plugin_loads");
    if (plugin_loads) loads_during_open = plugin_loads();
}
- (unsigned long)value { return [super value] + 15; }
@end
int main(void) {
    if (alchemy_leaf_loads != 1) return 1;
    if (invalid || !plugin_header || !plugin_sections || replayed != 1) return 6;
    if (!plugin_loads || loads_during_open != 0 || plugin_loads() != 2) return 4;
    id leaf = alchemy_leaf_create();
    AlchemyDerived *derived = [[AlchemyDerived alloc] init];
    if ([leaf value] != 12 || [derived value] != 27 || alchemy_leaf_initializations != 2) return 2;
    if ([AlchemyLeaf categoryValue] != 2 || [AlchemyDerived categoryValue] != 2) return 5;
    if (strcmp(class_getName([derived class]), "AlchemyDerived") != 0) return 3;
    [leaf release]; [derived release];
    puts("Objective-C dylib: 12 27");
    return 0;
}
