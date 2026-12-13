#ifndef ALCHEMY_NSDOCUMENT_H
#define ALCHEMY_NSDOCUMENT_H
#include "../Foundation/Foundation.h"
#ifdef __OBJC__
@class NSWindow, NSWindowController, NSUndoManager;
typedef NS_ENUM(NSUInteger, NSDocumentChangeType) {
    NSChangeDone = 0, NSChangeUndone = 1, NSChangeCleared = 2,
    NSChangeReadOtherContents = 3, NSChangeAutosaved = 4, NSChangeRedone = 5,
    NSChangeDiscardable = 1 << 8
};
typedef NS_ENUM(NSUInteger, NSSaveOperationType) {
    NSSaveOperation = 0, NSSaveAsOperation = 1, NSSaveToOperation = 2,
    NSAutosaveElsewhereOperation = 3, NSAutosaveOperation = NSAutosaveElsewhereOperation,
    NSAutosaveInPlaceOperation = 4, NSAutosaveAsOperation = 5
};
@interface NSDocument : NSObject
+ (BOOL)autosavesInPlace;
+ (BOOL)preservesVersions;
- (instancetype)initWithType:(NSString *)type error:(NSError **)error;
- (instancetype)initWithContentsOfURL:(NSURL *)url ofType:(NSString *)type error:(NSError **)error;
@property(copy) NSURL *fileURL;
@property(copy) NSString *fileType;
@property(copy) NSDate *fileModificationDate;
@property(copy) NSURL *autosavedContentsFileURL;
@property(getter=isDraft) BOOL draft;
@property(copy) NSString *displayName;
@property(readonly, getter=isDocumentEdited) BOOL documentEdited;
@property(readonly) BOOL hasUnautosavedChanges;
- (void)updateChangeCount:(NSDocumentChangeType)change;
- (BOOL)readFromURL:(NSURL *)url ofType:(NSString *)type error:(NSError **)error;
- (BOOL)readFromData:(NSData *)data ofType:(NSString *)type error:(NSError **)error;
- (BOOL)revertToContentsOfURL:(NSURL *)url ofType:(NSString *)type error:(NSError **)error;
- (NSData *)dataOfType:(NSString *)type error:(NSError **)error;
- (BOOL)writeToURL:(NSURL *)url ofType:(NSString *)type error:(NSError **)error;
- (BOOL)writeToURL:(NSURL *)url ofType:(NSString *)type forSaveOperation:(NSSaveOperationType)operation
        originalContentsURL:(NSURL *)original error:(NSError **)error;
- (BOOL)writeSafelyToURL:(NSURL *)url ofType:(NSString *)type
        forSaveOperation:(NSSaveOperationType)operation error:(NSError **)error;
- (BOOL)saveToURL:(NSURL *)url ofType:(NSString *)type
        forSaveOperation:(NSSaveOperationType)operation error:(NSError **)error;
#ifdef __BLOCKS__
- (void)saveToURL:(NSURL *)url ofType:(NSString *)type forSaveOperation:(NSSaveOperationType)operation
        completionHandler:(void (^)(NSError *error))completion;
#endif
- (void)saveDocument:(id)sender;
- (void)saveDocumentAs:(id)sender;
- (void)saveDocumentTo:(id)sender;
@property(strong) NSUndoManager *undoManager;
@property BOOL hasUndoManager;
@property(readonly, copy) NSArray<NSWindowController *> *windowControllers;
- (void)makeWindowControllers;
- (void)addWindowController:(NSWindowController *)controller;
- (void)removeWindowController:(NSWindowController *)controller;
- (void)showWindows;
- (NSWindow *)windowForSheet;
- (void)close;
@end
#endif
#endif
