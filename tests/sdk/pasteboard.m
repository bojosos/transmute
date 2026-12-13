#import <AppKit/NSPasteboard.h>
#import <AppKit/NSPasteboardItem.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        // Exercise the file and image selection used by Blender's Cocoa backend
        // on a private pasteboard. Never touch the desktop clipboard.
        NSPasteboard *board = [NSPasteboard pasteboardWithUniqueName];
        if (!board || [NSPasteboard pasteboardWithName:board.name] != board) return 1;
        [board clearContents];
        NSURL *image = [NSURL fileURLWithPath:@"/tmp/My image #1.PNG" isDirectory:NO];
        NSURL *note = [NSURL fileURLWithPath:@"/tmp/note.txt" isDirectory:NO];
        NSURL *link = [NSURL URLWithString:@"https://test.invalid/picture.png"];
        if (!image.filePathURL || image.isFileReferenceURL) return 2;
        if (!link || link.filePathURL) return 14;
        // CFURL maps /tmp to the host's temporary volume. Check the URL
        // structure and escaping independently of that volume's path.
        if (![image.resourceSpecifier hasPrefix:@"///"] ||
            ![image.resourceSpecifier hasSuffix:@"/My%20image%20%231.PNG"]) return 15;
        if (![board writeObjects:@[note, link, image]]) return 3;
        if (board.pasteboardItems.count != 3 ||
            ![[board availableTypeFromArray:@[NSPasteboardTypeTIFF, NSPasteboardTypeFileURL]]
                isEqualToString:NSPasteboardTypeFileURL] ||
            ![board canReadItemWithDataConformingToTypes:@[@"public.url"]]) return 4;
        NSArray *classes = @[NSURL.class];
        NSDictionary *options = @{NSPasteboardURLReadingFileURLsOnlyKey: @YES,
                                  NSPasteboardURLReadingContentsConformToTypesKey: NSImage.imageTypes};
        NSArray<NSURL *> *files = [board readObjectsForClasses:classes options:options];
        if (files.count != 1 || ![files.firstObject.path isEqualToString:image.path] ||
            ![board canReadObjectForClasses:classes options:options]) return 5;
        if ([board readObjectsForClasses:classes options:nil].count != 3 ||
            [board readObjectsForClasses:classes options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}].count != 2)
            return 6;
        if ([board readObjectsForClasses:classes options:@{NSPasteboardURLReadingContentsConformToTypesKey:
            @[@"public.image"]}].count != 1 ||
            [board canReadObjectForClasses:classes options:@{NSPasteboardURLReadingContentsConformToTypesKey:
            @[@"public.audio"]}]) return 7;

        [board clearContents];
        NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
        NSString *custom = @"org.alchemy.bytes";
        const unsigned char bytes[] = {0, 0xff, 0x7f, 0, 1};
        NSData *data = [NSData dataWithBytes:bytes length:sizeof bytes];
        if (![item setData:data forType:custom] ||
            ![item setString:@"first" forType:NSPasteboardTypeString] ||
            ![board writeObjects:@[item, @"second"]]) return 8;
        [item setString:@"changed" forType:NSPasteboardTypeString];
        [item release];
        NSArray *strings = [board readObjectsForClasses:@[NSString.class] options:nil];
        if (strings.count != 2 || ![strings.firstObject isEqualToString:@"first"] ||
            ![strings.lastObject isEqualToString:@"second"] ||
            ![[board dataForType:custom] isEqualToData:data]) return 9;
        NSPasteboardItem *snapshot = board.pasteboardItems.firstObject;
        if (![[snapshot dataForType:custom] isEqualToData:data]) return 10;
        [snapshot setString:@"mutated" forType:NSPasteboardTypeString];
        if (![[board stringForType:NSPasteboardTypeString] isEqualToString:@"first"]) return 11;
        [board declareTypes:@[NSPasteboardTypeString] owner:nil];
        if ([board dataForType:custom] || ![board setString:@"text" forType:NSPasteboardTypeString] ||
            ![[board stringForType:NSPasteboardTypeString] isEqualToString:@"text"]) return 12;
        [board releaseGlobally];
        if (board.types.count || board.pasteboardItems.count) return 13;
    }
    puts("SDK pasteboard passed");
    return 0;
}
