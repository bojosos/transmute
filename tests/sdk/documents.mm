#import <AppKit/NSDocumentController.h>
#import <AppKit/NSWindow.h>
#import <AppKit/NSWindowController.h>
#import <Foundation/NSPathUtilities.h>
#include <stdio.h>

// The path lookup and bounded copy mirror the operations used by desktop
// applications to locate support data. The deferred window is never shown.
int main() {
    @autoreleasepool {
        NSArray<NSString *> *paths = NSSearchPathForDirectoriesInDomains(
            NSApplicationSupportDirectory, NSUserDomainMask, YES);
        if (!paths.count || !paths.firstObject.length) return 1;
        NSUInteger capacity = 32;
        NSUInteger count = MIN(paths.firstObject.length, capacity++);
        if (!count || count > 32 || capacity != 33) return 2;
        NSDocumentController *controller = NSDocumentController.sharedDocumentController;
        if (!controller || controller.documents.count) return 3;
        NSDocument *document = [[NSDocument alloc] init];
        document.fileURL = [NSURL fileURLWithPath:@"/tmp/Alchemy Example.txt"];
        document.fileType = @"public.plain-text";
        [controller addDocument:document];
        NSURL *same = [NSURL fileURLWithPath:@"/tmp/Alchemy Example.txt"];
        if (![document.fileURL isEqual:same] || document.fileURL.hash != same.hash ||
            [document.fileURL isEqual:nil] || [document.fileURL isEqual:@"Alchemy Example"]) return 11;
        if (controller.documents.count != 1 || [controller documentForURL:document.fileURL] != document ||
            [controller documentForURL:same] != document ||
            [controller documentForURL:[NSURL URLWithString:@"https://example.invalid/"]] != nil ||
            ![document.displayName isEqualToString:@"Alchemy Example"] ||
            ![document.fileType isEqualToString:@"public.plain-text"]) return 4;
        [document updateChangeCount:NSChangeDone];
        if (!document.documentEdited || !controller.hasEditedDocuments) return 5;
        [document updateChangeCount:NSChangeUndone];
        if (document.documentEdited || controller.hasEditedDocuments) return 6;
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,40,40)
            styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:YES];
        NSWindowController *wc = [[NSWindowController alloc] initWithWindow:window];
        if (!window || !wc || [controller documentForWindow:window]) return 8;
        [document addWindowController:wc];
        if ([controller documentForWindow:window] != document) return 9;
        [document removeWindowController:wc];
        if ([controller documentForWindow:window]) return 10;
        [document close];
        if (controller.documents.count) return 7;
    }
    puts("SDK documents passed");
    return 0;
}
