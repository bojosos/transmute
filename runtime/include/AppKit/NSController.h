#ifndef ALCHEMY_NSCONTROLLER_H
#define ALCHEMY_NSCONTROLLER_H
#include "AppKit.h"
#ifdef __OBJC__
@class NSPredicate;
@interface NSController : NSObject
@end
@interface NSObjectController : NSController
- (instancetype)initWithContent:(id)content;
@property (retain) id content;
@property (readonly) id selection;
@property (readonly) NSArray *selectedObjects;
@property Class objectClass;
@property (getter=isEditable) BOOL editable;
@property BOOL automaticallyPreparesContent;
@property (readonly) BOOL canAdd;
@property (readonly) BOOL canRemove;
- (id)newObject;
- (void)prepareContent;
- (void)addObject:(id)object;
- (void)removeObject:(id)object;
- (void)add:(id)sender;
- (void)remove:(id)sender;
@end

@interface NSArrayController : NSObjectController
@property BOOL avoidsEmptySelection;
@property BOOL preservesSelection;
@property BOOL selectsInsertedObjects;
@property BOOL clearsFilterPredicateOnInsertion;
@property BOOL automaticallyRearrangesObjects;
@property (copy) NSArray<NSSortDescriptor *> *sortDescriptors;
@property (retain) NSPredicate *filterPredicate;
@property (readonly) id arrangedObjects;
@property (readonly) NSIndexSet *selectionIndexes;
@property (readonly) NSUInteger selectionIndex;
@property (readonly) BOOL canInsert;
@property (readonly) BOOL canSelectNext;
@property (readonly) BOOL canSelectPrevious;
- (BOOL)setSelectionIndexes:(NSIndexSet *)indexes;
- (BOOL)setSelectionIndex:(NSUInteger)index;
- (BOOL)setSelectedObjects:(NSArray *)objects;
- (void)rearrangeObjects;
- (NSArray *)arrangeObjects:(NSArray *)objects;
- (void)addObjects:(NSArray *)objects;
- (void)insertObject:(id)object atArrangedObjectIndex:(NSUInteger)index;
- (void)removeObjectAtArrangedObjectIndex:(NSUInteger)index;
- (void)removeObjects:(NSArray *)objects;
- (void)insert:(id)sender;
- (void)selectNext:(id)sender;
- (void)selectPrevious:(id)sender;
@end

@interface NSTreeNode : NSObject
+ (instancetype)treeNodeWithRepresentedObject:(id)object;
- (instancetype)initWithRepresentedObject:(id)object;
@property (readonly) id representedObject;
@property (readonly) NSTreeNode *parentNode;
@property (readonly) NSArray<NSTreeNode *> *childNodes;
@property (readonly) NSMutableArray<NSTreeNode *> *mutableChildNodes;
@property (readonly, getter=isLeaf) BOOL leaf;
@property (readonly) NSIndexPath *indexPath;
- (NSTreeNode *)descendantNodeAtIndexPath:(NSIndexPath *)path;
@end

@interface NSTreeController : NSObjectController
@property (copy) NSString *childrenKeyPath;
@property (copy) NSString *leafKeyPath;
@property (copy) NSString *countKeyPath;
@property (copy) NSArray<NSSortDescriptor *> *sortDescriptors;
@property BOOL avoidsEmptySelection;
@property BOOL preservesSelection;
@property BOOL selectsInsertedObjects;
@property BOOL alwaysUsesMultipleValuesMarker;
@property (readonly) id arrangedObjects;
@property (readonly) NSArray<NSIndexPath *> *selectionIndexPaths;
@property (readonly) NSIndexPath *selectionIndexPath;
@property (readonly) NSArray<NSTreeNode *> *selectedNodes;
@property (readonly) BOOL canInsert;
- (BOOL)setSelectionIndexPaths:(NSArray<NSIndexPath *> *)paths;
- (BOOL)setSelectionIndexPath:(NSIndexPath *)path;
- (void)rearrangeObjects;
- (void)insert:(id)sender;
- (void)insertObject:(id)object atArrangedObjectIndexPath:(NSIndexPath *)path;
- (void)insertObjects:(NSArray *)objects atArrangedObjectIndexPaths:(NSArray<NSIndexPath *> *)paths;
- (void)removeObjectAtArrangedObjectIndexPath:(NSIndexPath *)path;
- (void)removeObjectsAtArrangedObjectIndexPaths:(NSArray<NSIndexPath *> *)paths;
- (void)moveNode:(NSTreeNode *)node toIndexPath:(NSIndexPath *)path;
- (void)moveNodes:(NSArray<NSTreeNode *> *)nodes toIndexPath:(NSIndexPath *)path;
@end
#endif
#endif
