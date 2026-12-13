#import <AppKit/NSDocumentController.h>
#include <stdio.h>

// Exercise the real document subclass entry points and file system without UI.
@interface NotesDocument : NSDocument
@property(strong) NSData *notes;
@end
@implementation NotesDocument
- (NSData *)dataOfType:(NSString *)type error:(NSError **)error {
    if ([type isEqualToString:@"reject"]) return nil;
    return self.notes;
}
- (BOOL)readFromData:(NSData *)data ofType:(NSString *)type error:(NSError **)error {
    if (!data.length) {
        if (error) *error = [NSError errorWithDomain:@"Notes" code:42 userInfo:nil];
        return NO;
    }
    self.notes = data;
    return YES;
}
@end

static int exercise(NSFileManager *manager, NSURL *directory) {
    NSURL *file = [directory URLByAppendingPathComponent:@"notes.txt"];
    NSURL *sibling = [directory URLByAppendingPathComponent:@"notes.txt.alchemy-saving"];
    NSURL *copy = [directory URLByAppendingPathComponent:@"export.txt"];
    NSURL *recovery = [directory URLByAppendingPathComponent:@"recovery.txt"];
    NSString *type = @"public.plain-text";
    NSData *first = [@"first" dataUsingEncoding:NSUTF8StringEncoding];
    NSData *last = [@"edited" dataUsingEncoding:NSUTF8StringEncoding];
    NSError *error = nil;
    NotesDocument *doc = [[NotesDocument alloc] initWithType:type error:&error];
    if (!doc || ![last writeToURL:sibling options:NSDataWritingWithoutOverwriting error:&error]) return 2;
    doc.notes = first;
    [doc updateChangeCount:NSChangeDone];
    if (![doc saveToURL:file ofType:type forSaveOperation:NSSaveAsOperation error:&error]) return 3;
    if (![[NSData dataWithContentsOfURL:sibling] isEqualToData:last]) return 4;
    NSDate *stamp = [manager attributesOfItemAtPath:file.path error:&error].fileModificationDate;
    if (![doc.fileModificationDate isEqualToDate:stamp] || ![doc.fileURL isEqual:file] ||
        doc.documentEdited || doc.hasUnautosavedChanges) return 5;

    doc.notes = last;
    [doc updateChangeCount:NSChangeDone];
    if (![doc saveToURL:copy ofType:type forSaveOperation:NSSaveToOperation error:&error] ||
        ![doc.fileURL isEqual:file] || !doc.documentEdited || !doc.hasUnautosavedChanges ||
        ![[NSData dataWithContentsOfURL:copy] isEqualToData:last]) return 6;
    if (![doc saveToURL:recovery ofType:type forSaveOperation:NSAutosaveElsewhereOperation error:&error] ||
        ![doc.fileURL isEqual:file] || ![doc.autosavedContentsFileURL isEqual:recovery] ||
        !doc.documentEdited || doc.hasUnautosavedChanges ||
        ![[NSData dataWithContentsOfURL:recovery] isEqualToData:last]) return 7;
    [doc updateChangeCount:NSChangeUndone];
    if (doc.documentEdited || !doc.hasUnautosavedChanges) return 8;
    [doc updateChangeCount:NSChangeRedone];
    if (!doc.documentEdited || doc.hasUnautosavedChanges) return 9;
    NSURL *missing = [[directory URLByAppendingPathComponent:@"absent" isDirectory:YES]
        URLByAppendingPathComponent:@"notes.txt"];
    if ([doc saveToURL:missing ofType:type forSaveOperation:NSSaveAsOperation error:&error] || !error ||
        ![doc.fileURL isEqual:file] || ![doc.fileModificationDate isEqualToDate:stamp] ||
        ![doc.autosavedContentsFileURL isEqual:recovery] || !doc.documentEdited || doc.hasUnautosavedChanges ||
        ![[NSData dataWithContentsOfURL:file] isEqualToData:first]) return 19;
    error = nil;
    if ([doc revertToContentsOfURL:missing ofType:type error:&error] || error.code != NSFileReadNoSuchFileError ||
        ![doc.notes isEqualToData:last] || ![doc.autosavedContentsFileURL isEqual:recovery]) return 20;
    error = nil;
    if (![[NSData data] writeToURL:copy options:NSDataWritingAtomic error:&error]) return 10;
    if ([doc revertToContentsOfURL:copy ofType:type error:&error] || error.code != 42 ||
        ![error.domain isEqualToString:@"Notes"] || !doc.documentEdited || ![doc.notes isEqualToData:last]) return 11;
    error = nil;
    if (![doc revertToContentsOfURL:file ofType:type error:&error] || ![doc.notes isEqualToData:first] ||
        doc.documentEdited || doc.hasUnautosavedChanges || doc.autosavedContentsFileURL) return 12;

    doc.notes = last;
    [doc updateChangeCount:NSChangeDone];
    __block int completions = 0;
    [doc saveToURL:file ofType:@"reject" forSaveOperation:NSSaveOperation completionHandler:^(NSError *failure) {
        if (failure.code == NSFileWriteUnknownError && [failure.domain isEqualToString:NSCocoaErrorDomain])
            ++completions;
    }];
    if (completions != 1 || !doc.documentEdited || ![doc.fileType isEqualToString:type] ||
        ![[NSData dataWithContentsOfURL:file] isEqualToData:first]) return 13;
    if (![doc saveToURL:file ofType:type forSaveOperation:NSAutosaveInPlaceOperation error:&error] ||
        doc.documentEdited || doc.hasUnautosavedChanges) return 14;
    [doc close];
    NotesDocument *reopened = [[NotesDocument alloc] initWithContentsOfURL:file ofType:type error:&error];
    if (![reopened.notes isEqualToData:last] || !reopened.fileModificationDate || reopened.documentEdited) return 15;
    [reopened updateChangeCount:NSChangeReadOtherContents];
    if (!reopened.documentEdited || !reopened.hasUnautosavedChanges) return 16;
    [reopened updateChangeCount:NSChangeAutosaved];
    if (!reopened.documentEdited || reopened.hasUnautosavedChanges) return 21;
    [reopened updateChangeCount:NSChangeUndone];
    [reopened updateChangeCount:NSChangeDone]; // New edit after undo discards the old redo checkpoint.
    if (!reopened.documentEdited || !reopened.hasUnautosavedChanges) return 22;
    NSURL *remote = [NSURL URLWithString:@"https://example.invalid/notes.txt"];
    if ([reopened saveToURL:remote ofType:type forSaveOperation:NSSaveAsOperation error:&error] ||
        error.code != NSFileWriteUnsupportedSchemeError || ![reopened.fileURL isEqual:file]) return 17;
    [reopened close];
    return 0;
}

int main(void) {
    @autoreleasepool {
        NSFileManager *manager = NSFileManager.defaultManager;
        NSURL *directory = [manager.temporaryDirectory
            URLByAppendingPathComponent:NSProcessInfo.processInfo.globallyUniqueString isDirectory:YES];
        if (![manager createDirectoryAtURL:directory withIntermediateDirectories:NO attributes:nil error:NULL]) return 1;
        int status = exercise(manager, directory);
        if (![manager removeItemAtURL:directory error:NULL]) return 18;
        if (status) return status;
    }
    puts("SDK document I/O passed");
    return 0;
}
