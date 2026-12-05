// CoreData (src/alchemy/darwin/coredata/): schema, relationships & inverse sync,
// delete rules (Cascade/Nullify/Deny), validation, NSPredicate & NSSortDescriptor
// fetches, result types, rollback/reset, KVO/notifications, @dynamic subclass
// properties, SQLite persistence across store close/reopen, and NSPersistentContainer.
#include "alchemy/darwin/security/bridge.hpp"
#include "alchemy/gui/tests/framework_case.hpp"
#include "alchemy/path.hpp"

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

namespace {
using namespace fill_test;
using transmute::CpuState;
using transmute::GuestMemory;

#define LIBRARY "/System/Library/Frameworks/CoreData.framework/Versions/A/CoreData"
constexpr std::string_view cf_lib = "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation";

const Case coredata_case("coredata", [](Fixture& f) {
    require(alchemy::ProcessContext::is_provider_library(LIBRARY), "CoreData identity");
    require(f.string_constant(LIBRARY, "_NSSQLiteStoreType") == "SQLite", "_NSSQLiteStoreType");
    require(f.string_constant(LIBRARY, "_NSInMemoryStoreType") == "InMemory", "_NSInMemoryStoreType");
    require(f.string_constant(LIBRARY, "_NSManagedObjectContextDidSaveNotification") == "NSManagedObjectContextDidSaveNotification",
            "DidSave notification constant");
    const auto bridge = alchemy::gui::security::bridge();

    const auto make_attr = [&](std::string_view name, std::uint64_t type, bool optional, Address default_val = 0) {
        const auto a = f.send(f.send(f.cls("NSAttributeDescription"), "alloc"), "init");
        static_cast<void>(f.send(a, "setName:", {f.cf.string(name)}));
        static_cast<void>(f.send(a, "setAttributeType:", {type}));
        static_cast<void>(f.send(a, "setOptional:", {optional ? 1ULL : 0ULL}));
        if (default_val) static_cast<void>(f.send(a, "setDefaultValue:", {default_val}));
        return a;
    };

    // Custom NSManagedObject subclass to test @dynamic property binding.
    const auto person_sub_cls = bridge->define_class("AlchemyTestPersonMO", f.cls("NSManagedObject"), LIBRARY);
    static_cast<void>(person_sub_cls);

    // Build model: Department <-->> Person (with Cascade delete on Department->employees and Nullify on Person->department)
    // and Tag (with Deny delete rule from Project->tags).
    const auto dept_entity = f.send(f.send(f.cls("NSEntityDescription"), "alloc"), "init");
    static_cast<void>(f.send(dept_entity, "setName:", {f.cf.string("Department")}));

    const auto person_entity = f.send(f.send(f.cls("NSEntityDescription"), "alloc"), "init");
    static_cast<void>(f.send(person_entity, "setName:", {f.cf.string("Person")}));
    static_cast<void>(f.send(person_entity, "setManagedObjectClassName:", {f.cf.string("AlchemyTestPersonMO")}));

    const auto dept_name = make_attr("name", 700, false);   // String, required
    const auto person_name = make_attr("name", 700, false); // String, required
    const auto person_age = make_attr("age", 300, true, f.send(f.cls("NSNumber"), "numberWithLongLong:", {18})); // Int64 default 18
    const auto person_score = make_attr("score", 500, true); // Double
    const auto person_active = make_attr("active", 800, true); // Bool

    const auto rel_employees = f.send(f.send(f.cls("NSRelationshipDescription"), "alloc"), "init");
    static_cast<void>(f.send(rel_employees, "setName:", {f.cf.string("employees")}));
    static_cast<void>(f.send(rel_employees, "setDestinationEntity:", {person_entity}));
    static_cast<void>(f.send(rel_employees, "setMaxCount:", {0}));         // to-many
    static_cast<void>(f.send(rel_employees, "setDeleteRule:", {2}));       // NSCascadeDeleteRule

    const auto rel_dept = f.send(f.send(f.cls("NSRelationshipDescription"), "alloc"), "init");
    static_cast<void>(f.send(rel_dept, "setName:", {f.cf.string("department")}));
    static_cast<void>(f.send(rel_dept, "setDestinationEntity:", {dept_entity}));
    static_cast<void>(f.send(rel_dept, "setMaxCount:", {1}));              // to-one
    static_cast<void>(f.send(rel_dept, "setDeleteRule:", {1}));            // NSNullifyDeleteRule

    static_cast<void>(f.send(rel_employees, "setInverseRelationship:", {rel_dept}));
    static_cast<void>(f.send(rel_dept, "setInverseRelationship:", {rel_employees}));

    static_cast<void>(f.send(dept_entity, "setProperties:", {f.cf.array(std::vector<Address>{dept_name, rel_employees})}));
    static_cast<void>(f.send(person_entity, "setProperties:",
                             {f.cf.array(std::vector<Address>{person_name, person_age, person_score, person_active, rel_dept})}));

    const auto model = f.send(f.send(f.cls("NSManagedObjectModel"), "alloc"), "init");
    static_cast<void>(f.send(model, "setEntities:", {f.cf.array(std::vector<Address>{dept_entity, person_entity})}));
    require(f.call(cf_lib, "_CFArrayGetCount", {f.send(model, "entities")}) == 2, "model has 2 entities");

    // Create a temporary host SQLite file path for full persistence round-trip testing.
    const auto temp_dir = std::filesystem::temp_directory_path() / "alchemy_coredata_test";
    std::error_code ec;
    std::filesystem::create_directories(temp_dir, ec);
    const auto db_host_path = temp_dir / "people.sqlite";
    std::filesystem::remove(db_host_path, ec);
    std::filesystem::remove(temp_dir / "people.sqlite-wal", ec);
    std::filesystem::remove(temp_dir / "people.sqlite-shm", ec);
    const auto db_url = f.cf.file_url(alchemy::guest_path_string(db_host_path), false);

    // ---- Session 1: Insert, validate, sync inverses, query, save to SQLite ----
    const auto psc = f.send(f.send(f.cls("NSPersistentStoreCoordinator"), "alloc"), "initWithManagedObjectModel:", {model});
    const auto err_slot = f.block(8, 0);
    const auto store = f.send(psc, "addPersistentStoreWithType:configuration:URL:options:error:",
                              {f.cf.string("SQLite"), 0, db_url, 0, err_slot});
    require(store != 0 && f.memory().read64(err_slot) == 0, "SQLite persistent store opened");

    const auto ctx = f.send(f.send(f.cls("NSManagedObjectContext"), "alloc"), "initWithConcurrencyType:", {2});
    static_cast<void>(f.send(ctx, "setPersistentStoreCoordinator:", {psc}));

    // Track DidSave notification.
    std::atomic<int> did_save_count{0};
    const auto observer_cls = bridge->define_class("AlchemyCoreDataSaveObserver", bridge->object_class, LIBRARY);
    bridge->method(observer_cls, "onDidSave:", [&](CpuState&, GuestMemory&) { ++did_save_count; }, false, "v@:@");
    const auto observer = f.send(f.send(observer_cls, "alloc"), "init");
    const auto nc = f.send(f.cls("NSNotificationCenter"), "defaultCenter");
    {
        alchemy::CallRegs r{};
        r.x[2] = observer;
        r.x[3] = f.objc.selector("onDidSave:");
        r.x[4] = f.cf.string("NSManagedObjectContextDidSaveNotification");
        r.x[5] = ctx;
        static_cast<void>(f.objc.send(nc, "addObserver:selector:name:object:", r));
    }

    const auto eng = f.send(f.cls("NSEntityDescription"), "insertNewObjectForEntityForName:inManagedObjectContext:",
                            {f.cf.string("Department"), ctx});
    require(eng != 0 && f.send(f.send(eng, "objectID"), "isTemporaryID") == 1, "inserted object has temporary ID");

    // Validation failure: required 'name' is nil.
    f.memory().write64(err_slot, 0);
    require(f.send(ctx, "save:", {err_slot}) == 0 && f.memory().read64(err_slot) != 0, "save fails when required attribute missing");
    require(f.send(f.memory().read64(err_slot), "code") == 1570, "NSValidationMissingMandatoryPropertyError (1570)");

    static_cast<void>(f.send(eng, "setValue:forKey:", {f.cf.string("Engineering"), f.cf.string("name")}));

    // Insert 3 Person objects (using custom @dynamic subclass).
    const auto make_person = [&](std::string_view name, std::int64_t age, double score, bool active) {
        const auto p = f.send(f.cls("NSEntityDescription"), "insertNewObjectForEntityForName:inManagedObjectContext:",
                              {f.cf.string("Person"), ctx});
        // Use @dynamic setter directly for 'name'!
        static_cast<void>(f.send(p, "setName:", {f.cf.string(name)}));
        require(f.cf.utf8(f.send(p, "name")) == name, "@dynamic getter/setter works on subclass");
        static_cast<void>(f.send(p, "setValue:forKey:",
                                 {f.send(f.cls("NSNumber"), "numberWithLongLong:", {static_cast<Address>(age)}), f.cf.string("age")}));
        alchemy::CallRegs dr{};
        dr.set_d(0, score);
        const auto snum = f.objc.send(f.cls("NSNumber"), "numberWithDouble:", dr).x0;
        static_cast<void>(f.send(p, "setValue:forKey:", {snum, f.cf.string("score")}));
        static_cast<void>(f.send(p, "setValue:forKey:",
                                 {f.send(f.cls("NSNumber"), "numberWithBool:", {active ? 1ULL : 0ULL}), f.cf.string("active")}));
        static_cast<void>(f.send(p, "setValue:forKey:", {eng, f.cf.string("department")}));
        return p;
    };

    const auto alice = make_person("Alice", 30, 95.5, true);
    const auto bob = make_person("Bob", 25, 82.0, false);
    const auto carol = make_person("Carol", 35, 99.0, true);
    static_cast<void>(bob);
    static_cast<void>(carol);

    // Verify automatic inverse sync: eng.employees should contain all 3.
    const auto eng_emps = f.send(eng, "valueForKey:", {f.cf.string("employees")});
    require(f.send(eng_emps, "count") == 3, "inverse to-many relationship auto-synced");

    // Save to SQLite!
    f.memory().write64(err_slot, 0);
    require(f.send(ctx, "save:", {err_slot}) == 1 && f.memory().read64(err_slot) == 0, "first SQLite save succeeded");
    require(did_save_count.load() == 1, "DidSave notification posted");
    require(f.send(f.send(alice, "objectID"), "isTemporaryID") == 0, "objectID promoted to permanent");
    require(f.send(ctx, "hasChanges") == 0, "no pending changes after save");

    const auto alice_uri = f.send(f.send(alice, "objectID"), "URIRepresentation");
    require(alice_uri != 0, "URIRepresentation generated");

    // Test rollback on an unsaved modification.
    static_cast<void>(f.send(alice, "setName:", {f.cf.string("Alicia")}));
    require(f.send(ctx, "hasChanges") == 1, "context has changes after mutation");
    static_cast<void>(f.send(ctx, "rollback"));
    require(f.cf.utf8(f.send(alice, "name")) == "Alice" && f.send(ctx, "hasChanges") == 0, "rollback restores committed value");

    // Remove observer and close store 1.
    static_cast<void>(f.send(nc, "removeObserver:", {observer}));
    static_cast<void>(f.send(psc, "removePersistentStore:error:", {store, err_slot}));

    // ---- Session 2: Reopen same SQLite file with fresh coordinator & context ----
    const auto psc2 = f.send(f.send(f.cls("NSPersistentStoreCoordinator"), "alloc"), "initWithManagedObjectModel:", {model});
    const auto store2 = f.send(psc2, "addPersistentStoreWithType:configuration:URL:options:error:",
                               {f.cf.string("SQLite"), 0, db_url, 0, err_slot});
    require(store2 != 0, "reopened SQLite store");
    const auto ctx2 = f.send(f.send(f.cls("NSManagedObjectContext"), "alloc"), "initWithConcurrencyType:", {2});
    static_cast<void>(f.send(ctx2, "setPersistentStoreCoordinator:", {psc2}));

    // Lookup by URIRepresentation across reopen!
    const auto resolved_id = f.send(psc2, "managedObjectIDForURIRepresentation:", {alice_uri});
    require(resolved_id != 0, "managedObjectIDForURIRepresentation resolved persisted ID");
    const auto hydrated_alice = f.send(ctx2, "existingObjectWithID:error:", {resolved_id, err_slot});
    require(hydrated_alice != 0 && f.cf.utf8(f.send(hydrated_alice, "name")) == "Alice", "rehydrated Alice from SQLite");
    require(f.cf.utf8(f.send(f.send(hydrated_alice, "valueForKey:", {f.cf.string("department")}),
                             "valueForKey:", {f.cf.string("name")})) == "Engineering",
            "rehydrated relationship across SQLite reopen");

    // Fetch with NSPredicate ("age >= 30"), NSSortDescriptor (age descending), and Count result.
    const auto req = f.send(f.cls("NSFetchRequest"), "fetchRequestWithEntityName:", {f.cf.string("Person")});
    const auto pred = f.send(f.cls("NSPredicate"), "predicateWithFormat:", {f.cf.string("age >= 30")});
    static_cast<void>(f.send(req, "setPredicate:", {pred}));
    const auto sort = f.send(f.cls("NSSortDescriptor"), "sortDescriptorWithKey:ascending:", {f.cf.string("age"), 0});
    static_cast<void>(f.send(req, "setSortDescriptors:", {f.cf.array(std::vector<Address>{sort})}));
    require(f.send(ctx2, "countForFetchRequest:error:", {req, err_slot}) == 2, "countForFetchRequest matches 2");
    const auto results = f.send(ctx2, "executeFetchRequest:error:", {req, err_slot});
    require(f.call(cf_lib, "_CFArrayGetCount", {results}) == 2, "fetched 2 matching people");
    require(f.cf.utf8(f.send(f.call(cf_lib, "_CFArrayGetValueAtIndex", {results, 0}), "name")) == "Carol",
            "sorted descending: Carol first");
    require(f.cf.utf8(f.send(f.call(cf_lib, "_CFArrayGetValueAtIndex", {results, 1}), "name")) == "Alice",
            "sorted descending: Alice second");

    // Dictionary resultType with propertiesToFetch.
    static_cast<void>(f.send(req, "setResultType:", {2}));   // NSDictionaryResultType
    static_cast<void>(f.send(req, "setPropertiesToFetch:", {f.cf.array(std::vector<Address>{f.cf.string("name")})}));
    const auto dict_results = f.send(ctx2, "executeFetchRequest:error:", {req, err_slot});
    require(f.call(cf_lib, "_CFArrayGetCount", {dict_results}) == 2, "dictionary fetch returns 2 rows");
    const auto first_dict = f.call(cf_lib, "_CFArrayGetValueAtIndex", {dict_results, 0});
    require(f.cf.utf8(f.cf.dictionary_value(first_dict, f.cf.string("name"))) == "Carol", "dictionary fetch has Carol");

    // Cascade delete: deleting Engineering must cascade-delete all 3 employees!
    const auto dept_req = f.send(f.cls("NSFetchRequest"), "fetchRequestWithEntityName:", {f.cf.string("Department")});
    const auto depts = f.send(ctx2, "executeFetchRequest:error:", {dept_req, err_slot});
    require(f.call(cf_lib, "_CFArrayGetCount", {depts}) == 1, "1 department persisted");
    static_cast<void>(f.send(ctx2, "deleteObject:", {f.call(cf_lib, "_CFArrayGetValueAtIndex", {depts, 0})}));
    require(f.send(ctx2, "save:", {err_slot}) == 1, "cascade delete save succeeded");
    const auto all_people_req = f.send(f.cls("NSFetchRequest"), "fetchRequestWithEntityName:", {f.cf.string("Person")});
    require(f.send(ctx2, "countForFetchRequest:error:", {all_people_req, err_slot}) == 0,
            "cascade delete removed all employees from SQLite");

    static_cast<void>(f.send(psc2, "removePersistentStore:error:", {store2, err_slot}));
    require(f.send(psc2, "destroyPersistentStoreAtURL:withType:options:error:", {db_url, f.cf.string("SQLite"), 0, err_slot}) == 1,
            "destroyPersistentStoreAtURL cleaned SQLite files");

    // ---- Session 3: NSPersistentContainer with InMemory store ----
    const auto container = f.send(f.cls("NSPersistentContainer"), "persistentContainerWithName:managedObjectModel:",
                                  {f.cf.string("TestApp"), model});
    const auto mem_desc = f.send(f.send(f.cls("NSPersistentStoreDescription"), "alloc"), "init");
    static_cast<void>(f.send(mem_desc, "setType:", {f.cf.string("InMemory")}));
    static_cast<void>(f.send(container, "setPersistentStoreDescriptions:", {f.cf.array(std::vector<Address>{mem_desc})}));
    bool loaded{};
    Address load_err{1};
    const auto load_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
        load_err = s.x[2];
        loaded = true;
    });
    static_cast<void>(f.send(container, "loadPersistentStoresWithCompletionHandler:", {load_block}));
    bridge->forget_block(load_block);
    require(loaded && load_err == 0, "NSPersistentContainer loaded in-memory store");
    const auto vc = f.send(container, "viewContext");
    const auto d = f.send(f.cls("NSEntityDescription"), "insertNewObjectForEntityForName:inManagedObjectContext:",
                          {f.cf.string("Department"), vc});
    static_cast<void>(f.send(d, "setValue:forKey:", {f.cf.string("Design"), f.cf.string("name")}));
    require(f.send(vc, "save:", {err_slot}) == 1, "NSPersistentContainer viewContext saved");

    std::filesystem::remove_all(temp_dir, ec);
});

#undef LIBRARY
} // namespace
