#include "objc_leaf.h"
static int (*plugin_loads)(void);
static int loads_during_open;
// This category must override the dependency's category even though the
// loader discovers the executable first.
@implementation AlchemyLeaf (ExecutableOverrides)
+ (unsigned long)categoryValue { return 2; }
@end
@interface AlchemyDerived : AlchemyLeaf
@end
@implementation AlchemyDerived
+ (void)load {
    // A nested dlopen publishes symbols immediately but defers both the
    // plugin class and its category's +load until this method returns.
    void *handle = dlopen("@executable_path/objc_plugin.bundle", 2);
    if (handle) plugin_loads = (int (*)(void))dlsym(handle, "alchemy_plugin_loads");
    if (plugin_loads) loads_during_open = plugin_loads();
}
- (unsigned long)value { return [super value] + 15; }
@end
int main(void) {
    if (alchemy_leaf_loads != 1) return 1;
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
