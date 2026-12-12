#ifndef ALCHEMY_NSDOCUMENTCONTROLLER_H
#define ALCHEMY_NSDOCUMENTCONTROLLER_H
#include "NSDocument.h"
#ifdef __OBJC__
@interface NSDocumentController : NSObject
@property(class, readonly, strong) NSDocumentController *sharedDocumentController;
@property(readonly, copy) NSArray<NSDocument *> *documents;
@property(readonly, strong) NSDocument *currentDocument;
@property(readonly) BOOL hasEditedDocuments;
@property NSTimeInterval autosavingDelay;
- (void)addDocument:(NSDocument *)document;
- (void)removeDocument:(NSDocument *)document;
- (NSDocument *)documentForURL:(NSURL *)url;
- (NSDocument *)documentForWindow:(NSWindow *)window;
- (Class)documentClassForType:(NSString *)type;
- (NSString *)displayNameForType:(NSString *)type;
- (NSString *)typeForContentsOfURL:(NSURL *)url error:(NSError **)error;
- (NSDocument *)makeUntitledDocumentOfType:(NSString *)type error:(NSError **)error;
- (NSDocument *)openUntitledDocumentAndDisplay:(BOOL)display error:(NSError **)error;
- (NSDocument *)makeDocumentWithContentsOfURL:(NSURL *)url ofType:(NSString *)type error:(NSError **)error;
#ifdef __BLOCKS__
- (void)openDocumentWithContentsOfURL:(NSURL *)url display:(BOOL)display
        completionHandler:(void (^)(NSDocument *document, BOOL alreadyOpen, NSError *error))completion;
#endif
@property(readonly, copy) NSArray<NSURL *> *recentDocumentURLs;
@property(readonly) NSUInteger maximumRecentDocumentCount;
- (void)noteNewRecentDocumentURL:(NSURL *)url;
- (void)clearRecentDocuments:(id)sender;
@end
#endif
#endif
