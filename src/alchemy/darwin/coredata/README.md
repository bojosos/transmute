# CoreData

`/System/Library/Frameworks/CoreData.framework/Versions/A/CoreData` (alchemy-fx).

* **Real:** Full CoreData object-graph and persistence stack:
  * **Schema:** `NSPropertyDescription`, `NSAttributeDescription` (Int16/32/64, Decimal, Double, Float, String, Boolean, Date, BinaryData, UUID, URI, Transformable, defaults, optional/transient), `NSRelationshipDescription` (to-one, to-many, ordered, inverse sync, NoAction/Nullify/Cascade/Deny delete rules, min/max counts), `NSEntityDescription` (subentities/inheritance, `isKindOfEntity:`, class/entity lookup & insert helpers), and `NSManagedObjectModel` (programmatic, `.mom`/`.momd` loading, `+mergedModelFromBundles:`).
  * **Persistence:** `NSPersistentStore`, `NSPersistentStoreDescription`, `NSPersistentStoreCoordinator`, `NSMergePolicy`, and `NSPersistentContainer` supporting both `NSInMemoryStoreType` and ACID on-disk `NSSQLiteStoreType` backed by the vendored public-domain SQLite 3.54.1 amalgamation (`third_party/sqlite/sqlite3.c`).
  * **Managed Objects & Contexts:** `NSManagedObjectID` (temporary -> permanent promotion, `URIRepresentation` round-tripping), `NSManagedObject` (KVC/KVO, `@dynamic` subclass property binding, `mutableSetValueForKey:`/`mutableOrderedSetValueForKey:` relationship proxies, `changedValues`/`committedValuesForKeys:`, lifecycle & validation hooks), `NSFetchRequest` (`NSPredicate` filtering, `NSSortDescriptor` sorting, `fetchLimit`/`fetchOffset`, `ManagedObject`/`ObjectID`/`Dictionary`/`Count` result types, `returnsDistinctResults`), and `NSManagedObjectContext` (`save:`, `rollback`, `reset`, `refreshObject:mergeChanges:`, `obtainPermanentIDsForObjects:error:`, `WillSave`/`ObjectsDidChange`/`DidSave` notifications).
* **Host dependencies:** none (uses vendored `alchemy_host_sqlite` C library and `ProcessContext::map_guest_path`).
* **Registration:** `install_coredata`, one row of the installer table after the fill-only set (fill-only, through `gui::values::Provider`).
* **Tests:** `tests/coredata_tests.cpp` (ctest `alchemy_gui_coredata`).
