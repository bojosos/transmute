#import <AppKit/AppKit.h>
#include <stdio.h>

static NSViewController *page(NSString *title) {
    NSViewController *controller = [[[NSViewController alloc] init] autorelease];
    controller.title = title;
    controller.view = [[[NSView alloc] initWithFrame:NSMakeRect(0, 0, 200, 80)] autorelease];
    return controller;
}

int main(void) {
    @autoreleasepool {
        NSArrayController *colors = [[NSArrayController alloc] initWithContent:@[@"Red", @"Blue", @"Rose"]];
        colors.filterPredicate = [NSPredicate predicateWithFormat:@"SELF BEGINSWITH[c] %@", @"r"];
        [colors rearrangeObjects];
        if ([colors.arrangedObjects count] != 2 || ![colors setSelectionIndex:1]) return 1;
        if (![colors.selectedObjects.firstObject isEqualToString:@"Rose"] || !colors.canSelectPrevious) return 2;
        [colors selectPrevious:nil];
        if (colors.selectionIndex != 0 || ![colors.selectedObjects.firstObject isEqualToString:@"Red"]) return 3;
        [colors release];

        NSTreeNode *root = [NSTreeNode treeNodeWithRepresentedObject:@"root"];
        NSTreeNode *child = [NSTreeNode treeNodeWithRepresentedObject:@"child"];
        [root.mutableChildNodes addObject:child];
        if (child.parentNode != root || root.isLeaf || !child.isLeaf) return 4;
        if (child.indexPath.length != 1 || [root descendantNodeAtIndexPath:child.indexPath] != child) return 5;
        [root.mutableChildNodes removeObjectAtIndex:0];
        if (child.parentNode || root.childNodes.count) return 6;

        NSTreeController *tree = [[NSTreeController alloc] init];
        tree.childrenKeyPath = @"items";
        NSDictionary *leaf = @{@"name": @"leaf", @"items": [NSArray array]};
        tree.content = @[@{@"name": @"branch", @"items": @[leaf]}];
        NSIndexPath *path = [[NSIndexPath indexPathWithIndex:0] indexPathByAddingIndex:0];
        if (![tree setSelectionIndexPath:path] || tree.selectedNodes.firstObject.representedObject != leaf ||
            tree.selectedObjects.firstObject != leaf) return 14;
        [tree release];

        NSSplitViewController *split = [[NSSplitViewController alloc] init];
        NSViewController *navigation = page(@"Navigation");
        NSSplitViewItem *sidebar = [NSSplitViewItem sidebarWithViewController:navigation];
        NSSplitViewItem *detail = [NSSplitViewItem splitViewItemWithViewController:page(@"Detail")];
        [split addSplitViewItem:detail];
        [split insertSplitViewItem:sidebar atIndex:0];
        if (split.view != split.splitView || split.splitView.arrangedSubviews.count != 2 ||
            [split splitViewItemForViewController:navigation] != sidebar) return 7;
        if (sidebar.behavior != NSSplitViewItemBehaviorSidebar || split.splitViewItems.firstObject != sidebar) return 8;
        [split removeSplitViewItem:sidebar];
        if (split.splitViewItems.count != 1 || [split splitViewItemForViewController:navigation]) return 9;
        [split release];

        NSTabViewController *tabs = [[NSTabViewController alloc] init];
        NSViewController *first = page(@"One");
        NSViewController *second = page(@"Two");
        NSTabViewItem *one = [NSTabViewItem tabViewItemWithViewController:first];
        NSTabViewItem *two = [NSTabViewItem tabViewItemWithViewController:second];
        [tabs addTabViewItem:one];
        [tabs addTabViewItem:two];
        tabs.selectedTabViewItemIndex = 1;
        if (tabs.tabView.selectedTabViewItem != two || two.view != second.view || ![two.label isEqualToString:@"Two"]) return 10;
        if (two.viewController != second || first.parentViewController != tabs || second.parentViewController != tabs) return 11;
        [tabs removeTabViewItem:two];
        if (second.parentViewController || tabs.childViewControllers.count != 1 || tabs.selectedTabViewItemIndex != 0) return 12;
        tabs.tabViewItems = @[two];
        if (first.parentViewController || second.parentViewController != tabs || tabs.childViewControllers.count != 1) return 13;
        [tabs release];
        if (second.parentViewController) return 15;
    }
    puts("SDK controllers passed");
    return 0;
}
