#include "alchemy/darwin/coredata/install.hpp"
#include "alchemy/darwin/coredata/sqlite_store.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/path.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// CoreData: full managed object model, entity/attribute/relationship schema,
// managed object IDs, managed objects (KVC/KVO, @dynamic accessors, inverse
// relationship sync, lifecycle hooks, validation), fetch requests (NSPredicate,
// NSSortDescriptor, limits/offsets, ManagedObject/ObjectID/Dictionary/Count
// result types), persistent store coordinator (NSInMemoryStoreType and real
// ACID NSSQLiteStoreType backed by vendored SQLite 3.54.1), managed object
// context (save/rollback/reset, Cascade/Nullify/Deny delete rules,
// WillSave/ObjectsDidChange/DidSave notifications), and NSPersistentContainer.
namespace alchemy::coredata {
namespace {

namespace fill = gui::fill;
using fill::Address;
using transmute::CpuState;
using transmute::GuestMemory;

constexpr std::string_view core_data = "/System/Library/Frameworks/CoreData.framework/Versions/A/CoreData";
constexpr std::string_view cocoa_error_domain = "NSCocoaErrorDomain";

// CoreData NSAttributeType enum values (Apple public documentation).
constexpr std::int64_t attr_undefined = 0;
constexpr std::int64_t attr_int16 = 100;
constexpr std::int64_t attr_int32 = 200;
constexpr std::int64_t attr_int64 = 300;
constexpr std::int64_t attr_decimal = 400;
constexpr std::int64_t attr_double = 500;
constexpr std::int64_t attr_float = 600;
constexpr std::int64_t attr_string = 700;
constexpr std::int64_t attr_boolean = 800;
constexpr std::int64_t attr_date = 900;
constexpr std::int64_t attr_binary_data = 1000;
constexpr std::int64_t attr_uuid = 1100;
constexpr std::int64_t attr_uri = 1200;
constexpr std::int64_t attr_transformable = 1800;

// CoreData NSDeleteRule enum values (0 = NoAction, left untouched).
constexpr std::int64_t delete_rule_nullify = 1;
constexpr std::int64_t delete_rule_cascade = 2;
constexpr std::int64_t delete_rule_deny = 3;

// CoreData NSFetchRequestResultType enum values.
constexpr std::uint64_t result_type_managed_object = 0;
constexpr std::uint64_t result_type_object_id = 1;
constexpr std::uint64_t result_type_dictionary = 2;
constexpr std::uint64_t result_type_count = 4;

// CoreData NSCocoaErrorDomain validation & store error codes.
constexpr std::int64_t err_validation_missing_mandatory = 1570;
constexpr std::int64_t err_validation_relationship_too_few = 1580;
constexpr std::int64_t err_validation_relationship_too_many = 1590;
constexpr std::int64_t err_validation_relationship_denied_delete = 1600;
constexpr std::int64_t err_persistent_store_open = 134030;
constexpr std::int64_t err_persistent_store_save = 134030;
constexpr std::int64_t err_managed_object_referential_integrity = 133000;

// ---- Host state payloads for CoreData ObjC objects ----

struct PropertyState final : ObjectPayload {
    std::string name;
    bool optional{true};
    bool transient{};
    Address user_info{};           // +1
    Address entity{};              // weak NSEntityDescription
    bool is_relationship{};
    // Attribute fields.
    std::int64_t attribute_type{attr_undefined};
    Address default_value{};       // +1
    bool allows_external_binary{};
    // Relationship fields.
    Address destination_entity{};  // weak NSEntityDescription
    Address inverse_relationship{}; // weak NSRelationshipDescription
    std::uint64_t max_count{1};    // 1 = to-one, 0 or >1 = to-many
    std::uint64_t min_count{0};
    bool ordered{};
    std::int64_t delete_rule{delete_rule_nullify};
};

struct EntityState final : ObjectPayload {
    std::string name;
    std::string managed_object_class_name{"NSManagedObject"};
    bool abstract_entity{};
    Address user_info{};                 // +1
    Address superentity{};               // weak
    std::vector<Address> properties;     // +1 each
    std::vector<Address> subentities;    // +1 each
};

struct ModelState final : ObjectPayload {
    std::vector<Address> entities;       // +1 each
};

struct ObjectIDState final : ObjectPayload {
    Address entity{};                    // +1 NSEntityDescription
    std::string entity_name;
    Address persistent_store{};          // weak NSPersistentStore
    std::string store_uuid;
    std::int64_t pk{};                   // >0 permanent, <0 temporary
    bool temporary{true};
};

struct StoreState final : ObjectPayload {
    std::string type;
    Address url{};                       // +1 NSURL
    Address options{};                   // +1 NSDictionary
    Address coordinator{};               // weak NSPersistentStoreCoordinator
    std::string configuration_name;
    bool read_only{};
    std::shared_ptr<SqliteStore> engine;
    std::mutex mutex;
};

struct StoreDescriptionState final : ObjectPayload {
    std::string type{"SQLite"};
    Address url{};                       // +1 NSURL
    std::string configuration;
    Address options{};                   // +1 NSMutableDictionary
    bool add_async{false};
    bool migrate_auto{true};
    bool infer_mapping{true};
    bool read_only{false};
};

struct CoordinatorState final : ObjectPayload {
    Address model{};                     // +1 NSManagedObjectModel
    std::vector<Address> stores;         // +1 NSPersistentStore
    std::mutex mutex;
};

struct FetchRequestState final : ObjectPayload {
    Address entity{};                    // +1 NSEntityDescription
    std::string entity_name;
    Address predicate{};                 // +1 NSPredicate
    Address sort_descriptors{};          // +1 NSArray<NSSortDescriptor*>
    std::uint64_t fetch_limit{};
    std::uint64_t fetch_offset{};
    std::uint64_t fetch_batch_size{};
    std::uint64_t result_type{result_type_managed_object};
    Address properties_to_fetch{};       // +1 NSArray
    Address prefetch_key_paths{};        // +1 NSArray
    bool returns_distinct{};
    bool includes_subentities{true};
    bool includes_pending_changes{true};
    bool returns_objects_as_faults{true};
};

struct ManagedObjectState final : ObjectPayload {
    Address entity{};                    // +1 NSEntityDescription
    std::string entity_name;
    Address context{};                   // weak NSManagedObjectContext
    Address object_id{};                 // +1 NSManagedObjectID
    std::map<std::string, Address> values;                  // +1 retained attribute values
    std::map<std::string, Address> committed_values;        // +1 retained snapshot at last save/fetch
    std::map<std::string, std::vector<Address>> rel_targets;           // weak NSManagedObject targets
    std::map<std::string, std::vector<Address>> committed_rel_targets; // weak snapshot
    bool inserted{};
    bool updated{};
    bool deleted{};
    bool fault{};
    bool syncing_inverse{};
};

struct ContextState final : ObjectPayload {
    std::int64_t concurrency_type{2};    // NSMainQueueConcurrencyType
    Address coordinator{};               // +1 NSPersistentStoreCoordinator
    Address parent_context{};            // +1 NSManagedObjectContext
    Address name{};                      // +1 NSString
    Address undo_manager{};              // +1 NSUndoManager
    Address merge_policy{};              // +1 NSMergePolicy
    bool auto_merge_from_parent{};
    std::vector<Address> registered;     // +1 NSManagedObject (context owns registered objects)
    std::map<std::int64_t, Address> by_pk; // permanent pk -> registered object (weak alias into `registered`)
    std::set<Address> inserted;
    std::set<Address> updated;
    std::set<Address> deleted;
    std::mutex mutex;
};

struct ContainerState final : ObjectPayload {
    std::string name;
    Address model{};                     // +1 NSManagedObjectModel
    Address coordinator{};               // +1 NSPersistentStoreCoordinator
    Address view_context{};              // +1 NSManagedObjectContext
    std::vector<Address> descriptions;   // +1 NSPersistentStoreDescription
};

struct RelProxyState final : ObjectPayload {
    Address owner{};                     // +1 NSManagedObject
    std::string key;
    bool ordered{};
};

class CoreDataProvider final : public gui::values::Provider {
public:
    using gui::values::Provider::Provider;
    void install();

private:
    Address property_cls_{};
    Address attribute_cls_{};
    Address relationship_cls_{};
    Address entity_cls_{};
    Address model_cls_{};
    Address object_id_cls_{};
    Address store_cls_{};
    Address store_desc_cls_{};
    Address merge_policy_cls_{};
    Address fetch_request_cls_{};
    Address managed_object_cls_{};
    Address coordinator_cls_{};
    Address context_cls_{};
    Address container_cls_{};
    Address rel_set_proxy_cls_{};
    Address rel_ordered_proxy_cls_{};

    std::atomic<std::int64_t> next_temp_pk_{-1};
    std::mutex dynamic_cls_mutex_;
    std::set<std::pair<Address, std::string>> bound_dynamic_methods_;

    std::string text(Address obj) { return obj ? cf.utf8(obj) : std::string(); }

    Address send0(Address recv, std::string_view sel) { return recv ? objc.send(recv, sel, CallRegs{}).x0 : 0; }
    Address send1(Address recv, std::string_view sel, Address a0) {
        if (!recv) return 0;
        CallRegs r{};
        r.x[2] = a0;
        return objc.send(recv, sel, r).x0;
    }
    Address send2(Address recv, std::string_view sel, Address a0, Address a1) {
        if (!recv) return 0;
        CallRegs r{};
        r.x[2] = a0;
        r.x[3] = a1;
        return objc.send(recv, sel, r).x0;
    }

    Address make_set(const std::vector<Address>& items, bool is_mutable = false) {
        const auto arr = cf.array(items);
        const auto cls_addr = objc.find_class(is_mutable ? "NSMutableSet" : "NSSet");
        const auto s = send1(cls_addr, "setWithArray:", arr);
        release(arr);
        return s;   // autoreleased
    }

    Address make_ordered_set(const std::vector<Address>& items, bool is_mutable = false) {
        const auto arr = cf.array(items);
        const auto cls_addr = objc.find_class(is_mutable ? "NSMutableOrderedSet" : "NSOrderedSet");
        if (!cls_addr) {
            const auto out = bridge->autorelease(arr);
            return out;
        }
        const auto s = send1(cls_addr, "orderedSetWithArray:", arr);
        release(arr);
        return s;   // autoreleased
    }

    std::vector<Address> collection_items(Address collection) {
        if (!collection) return {};
        const auto all_sel = objc.selector("allObjects");
        if (objc.responds(collection, all_sel)) {
            return cf.array_values(objc.send(collection, all_sel, CallRegs{}).x0);
        }
        const auto arr_sel = objc.selector("array");
        if (objc.responds(collection, arr_sel)) {
            return cf.array_values(objc.send(collection, arr_sel, CallRegs{}).x0);
        }
        return cf.array_values(collection);
    }

    std::string host_path_for_url(Address url) {
        if (!url) return {};
        std::string guest = cf.url_path(url);
        if (guest.empty()) {
            const auto p = send0(url, "path");
            if (p) guest = text(p);
        }
        if (guest.empty()) return {};
        const auto mapped = process.map_guest_path ? process.map_guest_path(guest) : utf8_path(guest);
        return path_utf8(mapped);
    }

    void write_error(GuestMemory& mem, Address error_out, std::int64_t code, std::string_view desc,
                     Address extra_user_info = 0) {
        if (!error_out) return;
        Address err = 0;
        if (extra_user_info) {
            const auto err_cls = objc.find_class("NSError");
            const auto dom = cf.string(cocoa_error_domain);
            CallRegs r{};
            r.x[2] = dom;
            r.x[3] = static_cast<Address>(code);
            r.x[4] = extra_user_info;
            err = objc.send(err_cls, "errorWithDomain:code:userInfo:", r).x0;
            release(dom);
        } else {
            const auto e = bridge->error(cocoa_error_domain, code, desc);
            err = bridge->autorelease(e);
        }
        mem.write64(error_out, err);
    }

    // Collects all properties of an entity including inherited superentity properties.
    std::vector<Address> all_entity_properties(Address entity_obj) {
        std::vector<Address> chain;
        for (auto cur = entity_obj; cur;) {
            chain.push_back(cur);
            const auto es = objc.find_host_state<EntityState>(cur);
            cur = es ? es->superentity : 0;
        }
        std::reverse(chain.begin(), chain.end());
        std::vector<Address> result;
        std::map<std::string, std::size_t> index_by_name;
        for (const auto e : chain) {
            const auto es = objc.find_host_state<EntityState>(e);
            if (!es) continue;
            for (const auto prop : es->properties) {
                const auto ps = objc.find_host_state<PropertyState>(prop);
                if (!ps || ps->name.empty()) continue;
                if (const auto it = index_by_name.find(ps->name); it != index_by_name.end()) {
                    result[it->second] = prop;
                } else {
                    index_by_name[ps->name] = result.size();
                    result.push_back(prop);
                }
            }
        }
        return result;
    }

    Address find_property(Address entity_obj, std::string_view name) {
        for (const auto prop : all_entity_properties(entity_obj)) {
            const auto ps = objc.find_host_state<PropertyState>(prop);
            if (ps && ps->name == name) return prop;
        }
        return 0;
    }

    Address find_entity_in_model(Address model_obj, std::string_view name) {
        const auto ms = model_obj ? objc.find_host_state<ModelState>(model_obj) : nullptr;
        if (!ms) return 0;
        for (const auto e : ms->entities) {
            const auto es = objc.find_host_state<EntityState>(e);
            if (es && es->name == name) return e;
        }
        return 0;
    }

    bool entity_is_kind_of(Address entity_obj, Address target_entity) {
        for (auto cur = entity_obj; cur;) {
            if (cur == target_entity) return true;
            const auto es = objc.find_host_state<EntityState>(cur);
            cur = es ? es->superentity : 0;
        }
        return false;
    }

    void collect_subentity_names(Address model_obj, Address root_entity, bool include_sub, std::vector<std::string>& out) {
        const auto root_es = root_entity ? objc.find_host_state<EntityState>(root_entity) : nullptr;
        if (!root_es) return;
        out.push_back(root_es->name);
        if (!include_sub) return;
        const auto ms = model_obj ? objc.find_host_state<ModelState>(model_obj) : nullptr;
        if (!ms) return;
        for (const auto e : ms->entities) {
            if (e == root_entity) continue;
            if (entity_is_kind_of(e, root_entity)) {
                if (const auto es = objc.find_host_state<EntityState>(e)) out.push_back(es->name);
            }
        }
    }

    Address coordinator_for_context(Address ctx_obj) {
        for (auto cur = ctx_obj; cur;) {
            const auto cs = objc.find_host_state<ContextState>(cur);
            if (!cs) break;
            if (cs->coordinator) return cs->coordinator;
            cur = cs->parent_context;
        }
        return 0;
    }

    Address model_for_context(Address ctx_obj) {
        const auto psc = coordinator_for_context(ctx_obj);
        const auto ps = psc ? objc.find_host_state<CoordinatorState>(psc) : nullptr;
        return ps ? ps->model : 0;
    }

    // ---- Value serialization between Foundation ObjC objects and SQLite StoreValue ----
    StoreValue to_store_value(Address obj, std::int64_t attr_type) {
        StoreValue v;
        if (!obj) return v;
        const auto null_cls = objc.find_class("NSNull");
        if (null_cls && objc.object_class(obj) == null_cls) return v;

        const auto effective_type = [&]() -> std::int64_t {
            if (attr_type != attr_undefined && attr_type != attr_transformable) return attr_type;
            if (const auto k = cf.kind(obj)) {
                switch (*k) {
                case ObjectKind::string: return attr_string;
                case ObjectKind::boolean: return attr_boolean;
                case ObjectKind::number: return attr_double;
                case ObjectKind::date: return attr_date;
                case ObjectKind::data: return attr_binary_data;
                default: break;
                }
            }
            if (const auto uuid_cls = objc.find_class("NSUUID"); uuid_cls && objc.object_class(obj) == uuid_cls) return attr_uuid;
            if (const auto url_cls = objc.find_class("NSURL"); url_cls && objc.object_class(obj) == url_cls) return attr_uri;
            return attr_string;
        }();

        switch (effective_type) {
        case attr_int16:
        case attr_int32:
        case attr_int64:
            v.kind = ValueKind::int64_value;
            v.int_val = static_cast<std::int64_t>(send0(obj, "longLongValue"));
            return v;
        case attr_boolean:
            v.kind = ValueKind::bool_value;
            v.int_val = (send0(obj, "boolValue") & 0xff) ? 1 : 0;
            return v;
        case attr_double:
        case attr_float:
            v.kind = ValueKind::double_value;
            v.real_val = objc.send(obj, "doubleValue", CallRegs{}).d(0);
            return v;
        case attr_decimal:
            v.kind = ValueKind::decimal_value;
            v.text_val = text(send0(obj, "stringValue"));
            if (v.text_val.empty()) v.text_val = text(send0(obj, "description"));
            return v;
        case attr_string:
            v.kind = ValueKind::string_value;
            v.text_val = text(obj);
            return v;
        case attr_date:
            v.kind = ValueKind::date_value;
            v.real_val = cf.date_time(obj);
            return v;
        case attr_binary_data: {
            v.kind = ValueKind::data_value;
            const auto len = send0(obj, "length");
            const auto ptr = send0(obj, "bytes");
            if (len > 0 && ptr) {
                v.blob_val.resize(static_cast<std::size_t>(len));
                memory().read_bytes(ptr, v.blob_val);
            }
            return v;
        }
        case attr_uuid:
            v.kind = ValueKind::uuid_value;
            v.text_val = text(send0(obj, "UUIDString"));
            return v;
        case attr_uri:
            v.kind = ValueKind::uri_value;
            v.text_val = text(send0(obj, "absoluteString"));
            return v;
        default:
            v.kind = ValueKind::string_value;
            v.text_val = text(send0(obj, "description"));
            return v;
        }
    }

    // Returns a +1 retained guest Foundation object (or 0 for null).
    Address from_store_value(const StoreValue& v, std::int64_t attr_type) {
        switch (v.kind) {
        case ValueKind::null_value: return 0;
        case ValueKind::int64_value: {
            const auto num = send1(objc.find_class("NSNumber"), "numberWithLongLong:", static_cast<Address>(v.int_val));
            return retain(num);
        }
        case ValueKind::bool_value: {
            const auto num = send1(objc.find_class("NSNumber"), "numberWithBool:", v.int_val ? 1 : 0);
            return retain(num);
        }
        case ValueKind::double_value: {
            CallRegs r{};
            r.set_d(0, v.real_val);
            if (attr_type == attr_float) {
                r.v[0] = {std::bit_cast<std::uint32_t>(static_cast<float>(v.real_val)), 0};
                return retain(objc.send(objc.find_class("NSNumber"), "numberWithFloat:", r).x0);
            }
            return retain(objc.send(objc.find_class("NSNumber"), "numberWithDouble:", r).x0);
        }
        case ValueKind::decimal_value: {
            const auto dec_cls = objc.find_class("NSDecimalNumber");
            const auto str = cf.string(v.text_val);
            const auto out = dec_cls ? retain(send1(dec_cls, "decimalNumberWithString:", str)) : retain(str);
            release(str);
            return out;
        }
        case ValueKind::string_value: return cf.string(v.text_val);
        case ValueKind::date_value: return cf.date(v.real_val);
        case ValueKind::data_value: {
            const auto data_cls = objc.find_class("NSData");
            if (v.blob_val.empty()) return retain(send0(data_cls, "data"));
            const auto buf = process.allocate_guest(v.blob_val.size(), 8);
            memory().write_bytes(buf, v.blob_val);
            const auto data = retain(send2(data_cls, "dataWithBytes:length:", buf, v.blob_val.size()));
            process.release_guest(buf);
            return data;
        }
        case ValueKind::uuid_value: {
            const auto uuid_cls = objc.find_class("NSUUID");
            if (!uuid_cls) return cf.string(v.text_val);
            const auto str = cf.string(v.text_val);
            const auto u = send1(send0(uuid_cls, "alloc"), "initWithUUIDString:", str);
            release(str);
            return u;
        }
        case ValueKind::uri_value: {
            const auto url_cls = objc.find_class("NSURL");
            if (!url_cls) return cf.string(v.text_val);
            const auto str = cf.string(v.text_val);
            const auto u = retain(send1(url_cls, "URLWithString:", str));
            release(str);
            return u;
        }
        }
        return 0;
    }

    Address make_object_id(Address entity_obj, Address store_obj, std::int64_t pk, bool temporary) {
        const auto oid = objc.allocate(object_id_cls_);
        const auto st = objc.host_state<ObjectIDState>(oid);
        st->entity = retain(entity_obj);
        if (const auto es = entity_obj ? objc.find_host_state<EntityState>(entity_obj) : nullptr) st->entity_name = es->name;
        st->persistent_store = store_obj;
        if (const auto ss = store_obj ? objc.find_host_state<StoreState>(store_obj) : nullptr; ss && ss->engine)
            st->store_uuid = ss->engine->store_uuid();
        st->pk = pk;
        st->temporary = temporary;
        return oid;   // +1
    }

    // Binds @dynamic property accessors onto a custom NSManagedObject subclass
    // so `[sub title]` and `[sub setTitle:x]` route cleanly through valueForKey:/setValue:forKey:.
    void bind_dynamic_property(Address target_cls, const std::string& prop_name) {
        if (!target_cls || target_cls == managed_object_cls_ || prop_name.empty()) return;
        {
            std::lock_guard lock(dynamic_cls_mutex_);
            if (!bound_dynamic_methods_.insert({target_cls, prop_name}).second) return;
        }
        // Getter: -<prop>
        const auto getter_sel = objc.selector(prop_name);
        const auto check_proto = objc.allocate(target_cls);
        const bool has_getter = objc.responds(check_proto, getter_sel);
        std::string setter_name = "set";
        setter_name.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(prop_name[0]))));
        setter_name.append(prop_name.substr(1));
        setter_name.push_back(':');
        const auto setter_sel = objc.selector(setter_name);
        const bool has_setter = objc.responds(check_proto, setter_sel);
        release(check_proto);

        if (!has_getter) {
            static_cast<void>(objc.add_native_method(
                target_cls, prop_name,
                [this, prop_name](CpuState& s, GuestMemory&) {
                    const auto key = cf.string(prop_name);
                    s.x[0] = send1(s.x[0], "valueForKey:", key);
                    release(key);
                },
                false, "@@:"));
        }
        if (!has_setter) {
            static_cast<void>(objc.add_native_method(
                target_cls, setter_name,
                [this, prop_name](CpuState& s, GuestMemory&) {
                    const auto key = cf.string(prop_name);
                    static_cast<void>(send2(s.x[0], "setValue:forKey:", s.x[2], key));
                    release(key);
                },
                false, "v@:@"));
        }
    }

    void bind_entity_dynamic_properties(Address target_cls, Address entity_obj) {
        if (!target_cls || target_cls == managed_object_cls_ || !entity_obj) return;
        for (const auto prop : all_entity_properties(entity_obj)) {
            if (const auto ps = objc.find_host_state<PropertyState>(prop)) bind_dynamic_property(target_cls, ps->name);
        }
    }

    void mark_object_updated(Address obj) {
        const auto ms = objc.find_host_state<ManagedObjectState>(obj);
        if (!ms || ms->inserted || ms->deleted) return;
        ms->updated = true;
        if (const auto cs = ms->context ? objc.find_host_state<ContextState>(ms->context) : nullptr) {
            std::lock_guard lock(cs->mutex);
            cs->updated.insert(obj);
        }
    }

    void disconnect_inverse(Address source_obj, const PropertyState& rel, Address old_target) {
        if (!old_target || !rel.inverse_relationship) return;
        const auto inv_ps = objc.find_host_state<PropertyState>(rel.inverse_relationship);
        const auto target_ms = objc.find_host_state<ManagedObjectState>(old_target);
        if (!inv_ps || !target_ms || target_ms->syncing_inverse) return;
        target_ms->syncing_inverse = true;
        const auto key = cf.string(inv_ps->name);
        static_cast<void>(send1(old_target, "willChangeValueForKey:", key));
        auto& vec = target_ms->rel_targets[inv_ps->name];
        std::erase(vec, source_obj);
        mark_object_updated(old_target);
        static_cast<void>(send1(old_target, "didChangeValueForKey:", key));
        release(key);
        target_ms->syncing_inverse = false;
    }

    void connect_inverse(Address source_obj, const PropertyState& rel, Address new_target) {
        if (!new_target || !rel.inverse_relationship) return;
        const auto inv_ps = objc.find_host_state<PropertyState>(rel.inverse_relationship);
        const auto target_ms = objc.find_host_state<ManagedObjectState>(new_target);
        if (!inv_ps || !target_ms || target_ms->syncing_inverse) return;
        target_ms->syncing_inverse = true;
        const auto key = cf.string(inv_ps->name);
        static_cast<void>(send1(new_target, "willChangeValueForKey:", key));
        auto& vec = target_ms->rel_targets[inv_ps->name];
        const bool inv_to_many = inv_ps->max_count == 0 || inv_ps->max_count > 1;
        if (!inv_to_many) {
            for (const auto prev : vec) {
                if (prev != source_obj) disconnect_inverse(new_target, *inv_ps, prev);
            }
            vec.clear();
            vec.push_back(source_obj);
        } else if (std::find(vec.begin(), vec.end(), source_obj) == vec.end()) {
            vec.push_back(source_obj);
        }
        mark_object_updated(new_target);
        static_cast<void>(send1(new_target, "didChangeValueForKey:", key));
        release(key);
        target_ms->syncing_inverse = false;
    }

    void set_managed_property(Address obj, std::string_view key_sv, Address value, bool send_kvo) {
        const auto ms = objc.find_host_state<ManagedObjectState>(obj);
        if (!ms) return;
        const auto prop = find_property(ms->entity, key_sv);
        const auto ps = prop ? objc.find_host_state<PropertyState>(prop) : nullptr;
        const std::string key_str(key_sv);
        Address key_cf{};
        if (send_kvo) {
            key_cf = cf.string(key_sv);
            static_cast<void>(send1(obj, "willChangeValueForKey:", key_cf));
        }

        if (ps && ps->is_relationship) {
            const bool to_many = ps->max_count == 0 || ps->max_count > 1;
            std::vector<Address> next_targets;
            if (value) {
                const auto null_cls = objc.find_class("NSNull");
                if (!null_cls || objc.object_class(value) != null_cls) {
                    if (to_many) {
                        for (const auto item : collection_items(value)) {
                            if (item && std::find(next_targets.begin(), next_targets.end(), item) == next_targets.end())
                                next_targets.push_back(item);
                        }
                    } else {
                        next_targets.push_back(value);
                    }
                }
            }
            const auto old_targets = ms->rel_targets[key_str];
            ms->rel_targets[key_str] = next_targets;
            if (!ms->syncing_inverse) {
                ms->syncing_inverse = true;
                for (const auto old_t : old_targets) {
                    if (std::find(next_targets.begin(), next_targets.end(), old_t) == next_targets.end())
                        disconnect_inverse(obj, *ps, old_t);
                }
                for (const auto new_t : next_targets) {
                    if (std::find(old_targets.begin(), old_targets.end(), new_t) == old_targets.end())
                        connect_inverse(obj, *ps, new_t);
                }
                ms->syncing_inverse = false;
            }
            mark_object_updated(obj);
        } else {
            const auto null_cls = objc.find_class("NSNull");
            const Address clean_val = (value && (!null_cls || objc.object_class(value) != null_cls)) ? retain(value) : 0;
            const auto old = std::exchange(ms->values[key_str], clean_val);
            release(old);
            mark_object_updated(obj);
        }

        if (send_kvo) {
            static_cast<void>(send1(obj, "didChangeValueForKey:", key_cf));
            release(key_cf);
        }
    }

    Address get_managed_property(Address obj, std::string_view key_sv) {
        const auto ms = objc.find_host_state<ManagedObjectState>(obj);
        if (!ms) return 0;
        const auto prop = find_property(ms->entity, key_sv);
        const auto ps = prop ? objc.find_host_state<PropertyState>(prop) : nullptr;
        const std::string key_str(key_sv);
        if (ps && ps->is_relationship) {
            const auto it = ms->rel_targets.find(key_str);
            const std::vector<Address> empty;
            const auto& targets = it != ms->rel_targets.end() ? it->second : empty;
            const bool to_many = ps->max_count == 0 || ps->max_count > 1;
            if (!to_many) return targets.empty() ? 0 : targets.front();
            return ps->ordered ? make_ordered_set(targets, false) : make_set(targets, false);
        }
        const auto it = ms->values.find(key_str);
        return it != ms->values.end() ? it->second : 0;
    }

    void snapshot_committed(ManagedObjectState& ms) {
        for (const auto& [k, v] : ms.committed_values) { static_cast<void>(k); release(v); }
        ms.committed_values.clear();
        for (const auto& [k, v] : ms.values) ms.committed_values[k] = retain(v);
        ms.committed_rel_targets = ms.rel_targets;
    }

    Address allocate_managed_object(Address entity_obj, Address ctx_obj, Address oid_obj, bool for_insert) {
        const auto es = objc.find_host_state<EntityState>(entity_obj);
        Address target_cls = managed_object_cls_;
        if (es && !es->managed_object_class_name.empty() && es->managed_object_class_name != "NSManagedObject") {
            if (const auto custom = objc.find_class(es->managed_object_class_name)) {
                target_cls = custom;
                bind_entity_dynamic_properties(custom, entity_obj);
            }
        }
        const auto obj = objc.allocate(target_cls);
        const auto ms = objc.host_state<ManagedObjectState>(obj);
        ms->entity = retain(entity_obj);
        if (es) ms->entity_name = es->name;
        ms->context = ctx_obj;
        ms->object_id = retain(oid_obj);

        // Apply attribute default values.
        for (const auto prop : all_entity_properties(entity_obj)) {
            const auto ps = objc.find_host_state<PropertyState>(prop);
            if (ps && !ps->is_relationship && ps->default_value) {
                ms->values[ps->name] = retain(ps->default_value);
            }
        }

        if (ctx_obj) {
            const auto cs = objc.host_state<ContextState>(ctx_obj);
            std::lock_guard lock(cs->mutex);
            cs->registered.push_back(retain(obj));
            const auto oid_st = objc.find_host_state<ObjectIDState>(oid_obj);
            if (oid_st && !oid_st->temporary && oid_st->pk > 0) cs->by_pk[oid_st->pk] = obj;
            if (for_insert) {
                ms->inserted = true;
                cs->inserted.insert(obj);
            }
        }
        if (for_insert) static_cast<void>(send0(obj, "awakeFromInsert"));
        return obj;   // +1
    }

    // Hydrates a row by permanent PK into `ctx_obj` (returning an existing registered object if present).
    Address hydrate_pk(Address ctx_obj, Address store_obj, std::int64_t pk, std::set<std::int64_t>& in_progress) {
        const auto cs = objc.host_state<ContextState>(ctx_obj);
        {
            std::lock_guard lock(cs->mutex);
            if (const auto it = cs->by_pk.find(pk); it != cs->by_pk.end()) return it->second;
        }
        const auto ss = store_obj ? objc.find_host_state<StoreState>(store_obj) : nullptr;
        if (!ss || !ss->engine) return 0;
        std::optional<StoredRow> row;
        {
            std::lock_guard lock(ss->mutex);
            row = ss->engine->load_object(pk);
        }
        if (!row) return 0;
        const auto model = model_for_context(ctx_obj);
        const auto entity = find_entity_in_model(model, row->entity);
        if (!entity) return 0;
        const auto oid = make_object_id(entity, store_obj, pk, false);
        const auto obj = allocate_managed_object(entity, ctx_obj, oid, false);
        release(oid);
        const auto ms = objc.host_state<ManagedObjectState>(obj);
        for (const auto& [attr, val] : row->attributes) {
            const auto prop = find_property(entity, attr);
            const auto ps = prop ? objc.find_host_state<PropertyState>(prop) : nullptr;
            const auto guest_val = from_store_value(val, ps ? ps->attribute_type : attr_undefined);
            release(std::exchange(ms->values[attr], guest_val));
        }
        in_progress.insert(pk);
        for (const auto& [rel, target_pks] : row->relationships) {
            auto& dst = ms->rel_targets[rel];
            dst.clear();
            for (const auto dst_pk : target_pks) {
                Address target_obj = 0;
                if (in_progress.contains(dst_pk)) {
                    std::lock_guard lock(cs->mutex);
                    if (const auto it = cs->by_pk.find(dst_pk); it != cs->by_pk.end()) target_obj = it->second;
                } else {
                    target_obj = hydrate_pk(ctx_obj, store_obj, dst_pk, in_progress);
                }
                if (target_obj && std::find(dst.begin(), dst.end(), target_obj) == dst.end()) dst.push_back(target_obj);
            }
        }
        snapshot_committed(*ms);
        static_cast<void>(send0(obj, "awakeFromFetch"));
        release(obj);   // Context holds the owning +1 reference in cs->registered.
        return obj;
    }

    Address first_store_of(Address ctx_obj) {
        const auto psc = coordinator_for_context(ctx_obj);
        const auto ps = psc ? objc.find_host_state<CoordinatorState>(psc) : nullptr;
        if (!ps) return 0;
        std::lock_guard lock(ps->mutex);
        return ps->stores.empty() ? 0 : ps->stores.front();
    }

    void post_context_notification(std::string_view notif_name, Address ctx_obj, const std::vector<Address>& ins,
                                   const std::vector<Address>& upd, const std::vector<Address>& del) {
        const auto nc_cls = objc.find_class("NSNotificationCenter");
        if (!nc_cls) return;
        const auto nc = send0(nc_cls, "defaultCenter");
        if (!nc) return;
        const auto name_cf = cf.string(notif_name);
        Address user_info = 0;
        if (!ins.empty() || !upd.empty() || !del.empty()) {
            std::vector<std::pair<Address, Address>> pairs;
            if (!ins.empty()) pairs.emplace_back(cf.string("inserted"), retain(make_set(ins)));
            if (!upd.empty()) pairs.emplace_back(cf.string("updated"), retain(make_set(upd)));
            if (!del.empty()) pairs.emplace_back(cf.string("deleted"), retain(make_set(del)));
            user_info = cf.dictionary(pairs);
            for (const auto& [k, v] : pairs) { release(k); release(v); }
        }
        CallRegs r{};
        r.x[2] = name_cf;
        r.x[3] = ctx_obj;
        r.x[4] = user_info;
        static_cast<void>(objc.send(nc, "postNotificationName:object:userInfo:", r));
        release(name_cf);
        release(user_info);
    }

    bool validate_object(Address obj, GuestMemory& mem, Address error_out) {
        const auto ms = objc.find_host_state<ManagedObjectState>(obj);
        if (!ms || ms->deleted) return true;
        for (const auto prop : all_entity_properties(ms->entity)) {
            const auto ps = objc.find_host_state<PropertyState>(prop);
            if (!ps || ps->transient) continue;
            if (ps->is_relationship) {
                const auto it = ms->rel_targets.find(ps->name);
                std::size_t live_count = 0;
                if (it != ms->rel_targets.end()) {
                    for (const auto t : it->second) {
                        const auto tms = objc.find_host_state<ManagedObjectState>(t);
                        if (!tms || !tms->deleted) ++live_count;
                    }
                }
                if (!ps->optional && live_count == 0) {
                    write_error(mem, error_out, err_validation_missing_mandatory,
                                "CoreData: required relationship '" + ps->name + "' is empty");
                    return false;
                }
                if (ps->min_count > 0 && live_count < ps->min_count) {
                    write_error(mem, error_out, err_validation_relationship_too_few,
                                "CoreData: relationship '" + ps->name + "' has fewer items than minCount");
                    return false;
                }
                if (ps->max_count > 0 && live_count > ps->max_count) {
                    write_error(mem, error_out, err_validation_relationship_too_many,
                                "CoreData: relationship '" + ps->name + "' exceeds maxCount");
                    return false;
                }
            } else {
                const auto it = ms->values.find(ps->name);
                const bool has_value = it != ms->values.end() && it->second != 0;
                if (!ps->optional && !has_value) {
                    write_error(mem, error_out, err_validation_missing_mandatory,
                                "CoreData: required attribute '" + ps->name + "' is nil");
                    return false;
                }
            }
        }
        return true;
    }

    // Applies Cascade, Deny, and Nullify delete rules across pending deletions.
    bool propagate_deletions(Address ctx_obj, GuestMemory& mem, Address error_out) {
        const auto cs = objc.host_state<ContextState>(ctx_obj);
        // Step 1: expand Cascade deletions to a fixed point.
        bool added = true;
        while (added) {
            added = false;
            std::vector<Address> snapshot;
            {
                std::lock_guard lock(cs->mutex);
                snapshot.assign(cs->deleted.begin(), cs->deleted.end());
            }
            for (const auto del_obj : snapshot) {
                const auto ms = objc.find_host_state<ManagedObjectState>(del_obj);
                if (!ms) continue;
                for (const auto prop : all_entity_properties(ms->entity)) {
                    const auto ps = objc.find_host_state<PropertyState>(prop);
                    if (!ps || !ps->is_relationship || ps->delete_rule != delete_rule_cascade) continue;
                    const auto it = ms->rel_targets.find(ps->name);
                    if (it == ms->rel_targets.end()) continue;
                    for (const auto target : it->second) {
                        const auto tms = objc.find_host_state<ManagedObjectState>(target);
                        if (tms && !tms->deleted) {
                            tms->deleted = true;
                            static_cast<void>(send0(target, "prepareForDeletion"));
                            std::lock_guard lock(cs->mutex);
                            cs->deleted.insert(target);
                            added = true;
                        }
                    }
                }
            }
        }
        // Step 2: check Deny rules.
        std::vector<Address> all_deleted;
        {
            std::lock_guard lock(cs->mutex);
            all_deleted.assign(cs->deleted.begin(), cs->deleted.end());
        }
        for (const auto del_obj : all_deleted) {
            const auto ms = objc.find_host_state<ManagedObjectState>(del_obj);
            if (!ms) continue;
            for (const auto prop : all_entity_properties(ms->entity)) {
                const auto ps = objc.find_host_state<PropertyState>(prop);
                if (!ps || !ps->is_relationship || ps->delete_rule != delete_rule_deny) continue;
                const auto it = ms->rel_targets.find(ps->name);
                if (it == ms->rel_targets.end()) continue;
                for (const auto target : it->second) {
                    const auto tms = objc.find_host_state<ManagedObjectState>(target);
                    if (tms && !tms->deleted) {
                        write_error(mem, error_out, err_validation_relationship_denied_delete,
                                    "CoreData: deletion denied by relationship '" + ps->name + "'");
                        return false;
                    }
                }
            }
        }
        // Step 3: apply Nullify rules.
        for (const auto del_obj : all_deleted) {
            const auto ms = objc.find_host_state<ManagedObjectState>(del_obj);
            if (!ms) continue;
            for (const auto prop : all_entity_properties(ms->entity)) {
                const auto ps = objc.find_host_state<PropertyState>(prop);
                if (!ps || !ps->is_relationship || ps->delete_rule != delete_rule_nullify) continue;
                const auto it = ms->rel_targets.find(ps->name);
                if (it == ms->rel_targets.end()) continue;
                const auto targets_copy = it->second;
                for (const auto target : targets_copy) {
                    const auto tms = objc.find_host_state<ManagedObjectState>(target);
                    if (tms && !tms->deleted) disconnect_inverse(del_obj, *ps, target);
                }
            }
        }
        return true;
    }

    void install_constants();
    void install_schema_classes();
    void install_store_and_coordinator();
    void install_managed_object_and_fetch();
    void install_context_and_container();
};

void CoreDataProvider::install_constants() {
    string(core_data, "_NSSQLiteStoreType", "SQLite");
    string(core_data, "_NSInMemoryStoreType", "InMemory");
    string(core_data, "_NSBinaryStoreType", "Binary");
    string(core_data, "_NSXMLStoreType", "XML");

    string(core_data, "_NSMigratePersistentStoresAutomaticallyOption", "NSMigratePersistentStoresAutomaticallyOption");
    string(core_data, "_NSInferMappingModelAutomaticallyOption", "NSInferMappingModelAutomaticallyOption");
    string(core_data, "_NSReadOnlyPersistentStoreOption", "NSReadOnlyPersistentStoreOption");
    string(core_data, "_NSSQLitePragmasOption", "NSSQLitePragmasOption");
    string(core_data, "_NSStoreTypeKey", "NSStoreType");
    string(core_data, "_NSStoreUUIDKey", "NSStoreUUID");

    string(core_data, "_NSManagedObjectContextObjectsDidChangeNotification", "NSManagedObjectContextObjectsDidChangeNotification");
    string(core_data, "_NSManagedObjectContextWillSaveNotification", "NSManagedObjectContextWillSaveNotification");
    string(core_data, "_NSManagedObjectContextDidSaveNotification", "NSManagedObjectContextDidSaveNotification");
    string(core_data, "_NSPersistentStoreCoordinatorStoresDidChangeNotification",
           "NSPersistentStoreCoordinatorStoresDidChangeNotification");
    string(core_data, "_NSInsertedObjectsKey", "inserted");
    string(core_data, "_NSUpdatedObjectsKey", "updated");
    string(core_data, "_NSDeletedObjectsKey", "deleted");
    string(core_data, "_NSRefreshedObjectsKey", "refreshed");
    string(core_data, "_NSInvalidatedObjectsKey", "invalidated");
    string(core_data, "_NSAddedPersistentStoresKey", "added");
    string(core_data, "_NSRemovedPersistentStoresKey", "removed");

    string(core_data, "_NSDetailedErrorsKey", "NSDetailedErrors");
    string(core_data, "_NSValidationKeyErrorKey", "NSValidationErrorKey");
    string(core_data, "_NSValidationObjectErrorKey", "NSValidationErrorObject");
    string(core_data, "_NSValidationValueErrorKey", "NSValidationErrorValue");
    string(core_data, "_NSAffectedObjectsErrorKey", "NSAffectedObjectsErrorKey");
}

void CoreDataProvider::install_schema_classes() {
    // ---- NSPropertyDescription ----
    property_cls_ = cls(core_data, "NSPropertyDescription", "NSObject");
    method(property_cls_, "name", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.string(objc.host_state<PropertyState>(s.x[0])->name));
    });
    method(property_cls_, "setName:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->name = text(s.x[2]);
    }, false, "v@:@");
    method(property_cls_, "isOptional", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->optional ? 1 : 0;
    }, false, "B@:");
    method(property_cls_, "setOptional:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->optional = (s.x[2] & 0xff) != 0;
    }, false, "v@:B");
    method(property_cls_, "isTransient", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->transient ? 1 : 0;
    }, false, "B@:");
    method(property_cls_, "setTransient:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->transient = (s.x[2] & 0xff) != 0;
    }, false, "v@:B");
    method(property_cls_, "userInfo", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->user_info;
    });
    method(property_cls_, "setUserInfo:", [this](CpuState& s, GuestMemory&) {
        auto& slot = objc.host_state<PropertyState>(s.x[0])->user_info;
        release(std::exchange(slot, retain(s.x[2])));
    }, false, "v@:@");
    method(property_cls_, "entity", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->entity;
    });
    method(property_cls_, "copyWithZone:", [this](CpuState& s, GuestMemory&) {
        const auto src = objc.host_state<PropertyState>(s.x[0]);
        const auto copy = objc.allocate(objc.object_class(s.x[0]));
        const auto dst = objc.host_state<PropertyState>(copy);
        *dst = *src;
        dst->user_info = retain(src->user_info);
        dst->default_value = retain(src->default_value);
        s.x[0] = copy;
    });
    method(property_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto st = objc.find_host_state<PropertyState>(s.x[0])) {
            release(std::exchange(st->user_info, 0));
            release(std::exchange(st->default_value, 0));
        }
        static_cast<void>(objc.send_super(s.x[0], property_cls_, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- NSAttributeDescription ----
    attribute_cls_ = cls(core_data, "NSAttributeDescription", "NSPropertyDescription");
    method(attribute_cls_, "attributeType", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<Address>(objc.host_state<PropertyState>(s.x[0])->attribute_type);
    }, false, "Q@:");
    method(attribute_cls_, "setAttributeType:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->attribute_type = static_cast<std::int64_t>(s.x[2]);
    }, false, "v@:Q");
    method(attribute_cls_, "defaultValue", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->default_value;
    });
    method(attribute_cls_, "setDefaultValue:", [this](CpuState& s, GuestMemory&) {
        auto& slot = objc.host_state<PropertyState>(s.x[0])->default_value;
        release(std::exchange(slot, retain(s.x[2])));
    }, false, "v@:@");
    method(attribute_cls_, "allowsExternalBinaryDataStorage", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->allows_external_binary ? 1 : 0;
    }, false, "B@:");
    method(attribute_cls_, "setAllowsExternalBinaryDataStorage:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->allows_external_binary = (s.x[2] & 0xff) != 0;
    }, false, "v@:B");
    method(attribute_cls_, "attributeValueClassName", [this](CpuState& s, GuestMemory&) {
        const auto t = objc.host_state<PropertyState>(s.x[0])->attribute_type;
        const char* cls_name = "NSObject";
        switch (t) {
        case attr_int16: case attr_int32: case attr_int64: case attr_double: case attr_float: case attr_boolean:
            cls_name = "NSNumber"; break;
        case attr_decimal: cls_name = "NSDecimalNumber"; break;
        case attr_string: cls_name = "NSString"; break;
        case attr_date: cls_name = "NSDate"; break;
        case attr_binary_data: cls_name = "NSData"; break;
        case attr_uuid: cls_name = "NSUUID"; break;
        case attr_uri: cls_name = "NSURL"; break;
        default: break;
        }
        s.x[0] = bridge->autorelease(cf.string(cls_name));
    });

    // ---- NSRelationshipDescription ----
    relationship_cls_ = cls(core_data, "NSRelationshipDescription", "NSPropertyDescription");
    method(relationship_cls_, "init", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.send_super(s.x[0], relationship_cls_, objc.selector("init")).x0;
        if (s.x[0]) objc.host_state<PropertyState>(s.x[0])->is_relationship = true;
    });
    method(relationship_cls_, "destinationEntity", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->destination_entity;
    });
    method(relationship_cls_, "setDestinationEntity:", [this](CpuState& s, GuestMemory&) {
        auto st = objc.host_state<PropertyState>(s.x[0]);
        st->is_relationship = true;
        st->destination_entity = s.x[2];
    }, false, "v@:@");
    method(relationship_cls_, "inverseRelationship", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->inverse_relationship;
    });
    method(relationship_cls_, "setInverseRelationship:", [this](CpuState& s, GuestMemory&) {
        auto st = objc.host_state<PropertyState>(s.x[0]);
        st->is_relationship = true;
        st->inverse_relationship = s.x[2];
    }, false, "v@:@");
    method(relationship_cls_, "maxCount", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->max_count;
    }, false, "Q@:");
    method(relationship_cls_, "setMaxCount:", [this](CpuState& s, GuestMemory&) {
        auto st = objc.host_state<PropertyState>(s.x[0]);
        st->is_relationship = true;
        st->max_count = s.x[2];
    }, false, "v@:Q");
    method(relationship_cls_, "minCount", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->min_count;
    }, false, "Q@:");
    method(relationship_cls_, "setMinCount:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->min_count = s.x[2];
    }, false, "v@:Q");
    method(relationship_cls_, "isToMany", [this](CpuState& s, GuestMemory&) {
        const auto m = objc.host_state<PropertyState>(s.x[0])->max_count;
        s.x[0] = (m == 0 || m > 1) ? 1 : 0;
    }, false, "B@:");
    method(relationship_cls_, "isOrdered", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<PropertyState>(s.x[0])->ordered ? 1 : 0;
    }, false, "B@:");
    method(relationship_cls_, "setOrdered:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->ordered = (s.x[2] & 0xff) != 0;
    }, false, "v@:B");
    method(relationship_cls_, "deleteRule", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<Address>(objc.host_state<PropertyState>(s.x[0])->delete_rule);
    }, false, "Q@:");
    method(relationship_cls_, "setDeleteRule:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<PropertyState>(s.x[0])->delete_rule = static_cast<std::int64_t>(s.x[2]);
    }, false, "v@:Q");

    // ---- NSEntityDescription ----
    entity_cls_ = cls(core_data, "NSEntityDescription", "NSObject");
    method(entity_cls_, "name", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.string(objc.host_state<EntityState>(s.x[0])->name));
    });
    method(entity_cls_, "setName:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<EntityState>(s.x[0])->name = text(s.x[2]);
    }, false, "v@:@");
    method(entity_cls_, "managedObjectClassName", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.string(objc.host_state<EntityState>(s.x[0])->managed_object_class_name));
    });
    method(entity_cls_, "setManagedObjectClassName:", [this](CpuState& s, GuestMemory&) {
        const auto name = text(s.x[2]);
        objc.host_state<EntityState>(s.x[0])->managed_object_class_name = name.empty() ? "NSManagedObject" : name;
    }, false, "v@:@");
    method(entity_cls_, "isAbstract", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<EntityState>(s.x[0])->abstract_entity ? 1 : 0;
    }, false, "B@:");
    method(entity_cls_, "setAbstract:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<EntityState>(s.x[0])->abstract_entity = (s.x[2] & 0xff) != 0;
    }, false, "v@:B");
    method(entity_cls_, "userInfo", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<EntityState>(s.x[0])->user_info;
    });
    method(entity_cls_, "setUserInfo:", [this](CpuState& s, GuestMemory&) {
        auto& slot = objc.host_state<EntityState>(s.x[0])->user_info;
        release(std::exchange(slot, retain(s.x[2])));
    }, false, "v@:@");
    method(entity_cls_, "superentity", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<EntityState>(s.x[0])->superentity;
    });
    method(entity_cls_, "properties", [this](CpuState& s, GuestMemory&) {
        const auto props = all_entity_properties(s.x[0]);
        s.x[0] = bridge->autorelease(cf.array(props));
    });
    method(entity_cls_, "setProperties:", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.host_state<EntityState>(s.x[0]);
        std::vector<Address> next;
        if (s.x[2]) {
            for (const auto p : cf.array_values(s.x[2])) {
                if (!p) continue;
                next.push_back(retain(p));
                const auto ps = objc.host_state<PropertyState>(p);
                ps->entity = s.x[0];
                if (objc.object_class(p) == relationship_cls_) ps->is_relationship = true;
            }
        }
        const auto old = std::exchange(es->properties, std::move(next));
        for (const auto p : old) release(p);
    }, false, "v@:@");
    method(entity_cls_, "subentities", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.host_state<EntityState>(s.x[0]);
        s.x[0] = bridge->autorelease(cf.array(es->subentities));
    });
    method(entity_cls_, "setSubentities:", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.host_state<EntityState>(s.x[0]);
        std::vector<Address> next;
        if (s.x[2]) {
            for (const auto sub : cf.array_values(s.x[2])) {
                if (!sub) continue;
                next.push_back(retain(sub));
                objc.host_state<EntityState>(sub)->superentity = s.x[0];
            }
        }
        const auto old = std::exchange(es->subentities, std::move(next));
        for (const auto sub : old) release(sub);
    }, false, "v@:@");
    const auto build_prop_dict = [this](Address entity_obj, int filter_mode) -> Address {
        std::vector<std::pair<Address, Address>> pairs;
        for (const auto prop : all_entity_properties(entity_obj)) {
            const auto ps = objc.find_host_state<PropertyState>(prop);
            if (!ps || ps->name.empty()) continue;
            if (filter_mode == 1 && ps->is_relationship) continue;
            if (filter_mode == 2 && !ps->is_relationship) continue;
            pairs.emplace_back(cf.string(ps->name), retain(prop));
        }
        const auto d = cf.dictionary(pairs);
        for (const auto& [k, v] : pairs) { release(k); release(v); }
        return bridge->autorelease(d);
    };
    method(entity_cls_, "propertiesByName", [build_prop_dict](CpuState& s, GuestMemory&) { s.x[0] = build_prop_dict(s.x[0], 0); });
    method(entity_cls_, "attributesByName", [build_prop_dict](CpuState& s, GuestMemory&) { s.x[0] = build_prop_dict(s.x[0], 1); });
    method(entity_cls_, "relationshipsByName", [build_prop_dict](CpuState& s, GuestMemory&) { s.x[0] = build_prop_dict(s.x[0], 2); });
    method(entity_cls_, "subentitiesByName", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.host_state<EntityState>(s.x[0]);
        std::vector<std::pair<Address, Address>> pairs;
        for (const auto sub : es->subentities) {
            if (const auto sub_es = objc.find_host_state<EntityState>(sub))
                pairs.emplace_back(cf.string(sub_es->name), retain(sub));
        }
        const auto d = cf.dictionary(pairs);
        for (const auto& [k, v] : pairs) { release(k); release(v); }
        s.x[0] = bridge->autorelease(d);
    });
    method(entity_cls_, "isKindOfEntity:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = entity_is_kind_of(s.x[0], s.x[2]) ? 1 : 0;
    }, false, "B@:@");
    method(entity_cls_, "entityForName:inManagedObjectContext:", [this](CpuState& s, GuestMemory&) {
        const auto model = model_for_context(s.x[3]);
        s.x[0] = find_entity_in_model(model, text(s.x[2]));
    }, true);
    method(entity_cls_, "insertNewObjectForEntityForName:inManagedObjectContext:", [this](CpuState& s, GuestMemory&) {
        const auto model = model_for_context(s.x[3]);
        const auto entity = find_entity_in_model(model, text(s.x[2]));
        if (!entity) { s.x[0] = 0; return; }
        const auto oid = make_object_id(entity, first_store_of(s.x[3]), next_temp_pk_.fetch_sub(1), true);
        const auto obj = allocate_managed_object(entity, s.x[3], oid, true);
        release(oid);
        s.x[0] = bridge->autorelease(obj);
    }, true);
    method(entity_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EntityState>(s.x[0])) {
            release(std::exchange(es->user_info, 0));
            for (const auto p : std::exchange(es->properties, {})) release(p);
            for (const auto sub : std::exchange(es->subentities, {})) release(sub);
        }
        static_cast<void>(objc.send_super(s.x[0], entity_cls_, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- NSManagedObjectModel ----
    model_cls_ = cls(core_data, "NSManagedObjectModel", "NSObject");
    method(model_cls_, "entities", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.host_state<ModelState>(s.x[0]);
        s.x[0] = bridge->autorelease(cf.array(ms->entities));
    });
    method(model_cls_, "setEntities:", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.host_state<ModelState>(s.x[0]);
        std::vector<Address> next;
        if (s.x[2]) {
            for (const auto e : cf.array_values(s.x[2])) {
                if (e) next.push_back(retain(e));
            }
        }
        const auto old = std::exchange(ms->entities, std::move(next));
        for (const auto e : old) release(e);
    }, false, "v@:@");
    method(model_cls_, "entitiesByName", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.host_state<ModelState>(s.x[0]);
        std::vector<std::pair<Address, Address>> pairs;
        for (const auto e : ms->entities) {
            if (const auto es = objc.find_host_state<EntityState>(e); es && !es->name.empty())
                pairs.emplace_back(cf.string(es->name), retain(e));
        }
        const auto d = cf.dictionary(pairs);
        for (const auto& [k, v] : pairs) { release(k); release(v); }
        s.x[0] = bridge->autorelease(d);
    });
    method(model_cls_, "initWithContentsOfURL:", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], model_cls_, objc.selector("init")).x0;
        if (!self || !s.x[2]) { s.x[0] = self; return; }
        auto host_str = host_path_for_url(s.x[2]);
        std::error_code ec;
        auto p = utf8_path(host_str);
        if (std::filesystem::is_directory(p, ec)) {
            // .momd directory: look for VersionInfo.plist or first .mom file.
            const auto ver_plist = p / "VersionInfo.plist";
            std::filesystem::path mom_file;
            if (std::filesystem::exists(ver_plist, ec)) {
                const auto url = cf.file_url(guest_path_string(ver_plist), false);
                const auto dict = send1(objc.find_class("NSDictionary"), "dictionaryWithContentsOfURL:", url);
                release(url);
                if (dict) {
                    const auto k = cf.string("NSManagedObjectModel_CurrentVersionName");
                    const auto cur = cf.dictionary_value(dict, k);
                    release(k);
                    if (cur) mom_file = p / (text(cur) + ".mom");
                }
            }
            if (mom_file.empty() || !std::filesystem::exists(mom_file, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(p, ec)) {
                    if (entry.path().extension() == ".mom") { mom_file = entry.path(); break; }
                }
            }
            if (!mom_file.empty()) p = mom_file;
        }
        if (std::filesystem::is_regular_file(p, ec)) {
            const auto url = cf.file_url(guest_path_string(p), false);
            const auto data = send1(objc.find_class("NSData"), "dataWithContentsOfURL:", url);
            release(url);
            if (data) {
                if (const auto unarchiver_cls = objc.find_class("NSKeyedUnarchiver")) {
                    const auto decoded = send1(unarchiver_cls, "unarchiveObjectWithData:", data);
                    if (decoded && objc.object_class(decoded) == model_cls_) {
                        if (const auto src = objc.find_host_state<ModelState>(decoded)) {
                            auto dst = objc.host_state<ModelState>(self);
                            for (const auto e : src->entities) dst->entities.push_back(retain(e));
                        }
                    }
                }
            }
        }
        s.x[0] = self;
    });
    method(model_cls_, "mergedModelFromBundles:", [this](CpuState& s, GuestMemory&) {
        const auto merged = create(model_cls_);
        auto dst = objc.host_state<ModelState>(merged);
        std::vector<Address> bundles;
        if (s.x[2]) {
            bundles = cf.array_values(s.x[2]);
        } else if (const auto bcls = objc.find_class("NSBundle")) {
            if (const auto main_b = send0(bcls, "mainBundle")) bundles.push_back(main_b);
        }
        for (const auto b : bundles) {
            if (!b) continue;
            for (const auto* ext : {"momd", "mom"}) {
                const auto ext_str = cf.string(ext);
                const auto urls = send2(b, "URLsForResourcesWithExtension:subdirectory:", ext_str, 0);
                release(ext_str);
                if (!urls) continue;
                for (const auto u : cf.array_values(urls)) {
                    const auto m = send1(objc.allocate(model_cls_), "initWithContentsOfURL:", u);
                    if (const auto ms = m ? objc.find_host_state<ModelState>(m) : nullptr) {
                        for (const auto e : ms->entities) dst->entities.push_back(retain(e));
                    }
                    release(m);
                }
            }
        }
        s.x[0] = bridge->autorelease(merged);
    }, true);
    method(model_cls_, "copyWithZone:", [this](CpuState& s, GuestMemory&) {
        const auto src = objc.host_state<ModelState>(s.x[0]);
        const auto copy = create(model_cls_);
        const auto dst = objc.host_state<ModelState>(copy);
        for (const auto e : src->entities) dst->entities.push_back(retain(e));
        s.x[0] = copy;
    });
    method(model_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto ms = objc.find_host_state<ModelState>(s.x[0])) {
            for (const auto e : std::exchange(ms->entities, {})) release(e);
        }
        static_cast<void>(objc.send_super(s.x[0], model_cls_, objc.selector("dealloc")));
    }, false, "v@:");
}

void CoreDataProvider::install_store_and_coordinator() {
    // ---- NSMergePolicy ----
    merge_policy_cls_ = cls(core_data, "NSMergePolicy", "NSObject");
    integer_properties(merge_policy_cls_, {"mergeType"});
    method(merge_policy_cls_, "initWithMergeType:", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], merge_policy_cls_, objc.selector("init")).x0;
        if (self) store_integer(self, "mergeType", static_cast<std::int64_t>(s.x[2]));
        s.x[0] = self;
    }, false, "@@:Q");
    const auto policy_singleton = [&](const char* sel_name, const char* export_sym, std::int64_t type_val) {
        const auto instance = create(merge_policy_cls_);
        store_integer(instance, "mergeType", type_val);
        if (const auto rec = process.objects().find(instance)) rec->immortal = true;
        method(merge_policy_cls_, sel_name, [instance](CpuState& s, GuestMemory&) { s.x[0] = instance; }, true);
        value(core_data, export_sym, instance);
    };
    policy_singleton("errorMergePolicy", "_NSErrorMergePolicy", 0);
    policy_singleton("mergeByPropertyStoreTrumpMergePolicy", "_NSMergeByPropertyStoreTrumpMergePolicy", 1);
    policy_singleton("mergeByPropertyObjectTrumpMergePolicy", "_NSMergeByPropertyObjectTrumpMergePolicy", 2);
    policy_singleton("overwriteMergePolicy", "_NSOverwriteMergePolicy", 3);
    policy_singleton("rollbackMergePolicy", "_NSRollbackMergePolicy", 4);

    // ---- NSManagedObjectID ----
    object_id_cls_ = cls(core_data, "NSManagedObjectID", "NSObject");
    method(object_id_cls_, "entity", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ObjectIDState>(s.x[0])->entity;
    });
    method(object_id_cls_, "persistentStore", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ObjectIDState>(s.x[0])->persistent_store;
    });
    method(object_id_cls_, "isTemporaryID", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ObjectIDState>(s.x[0])->temporary ? 1 : 0;
    }, false, "B@:");
    method(object_id_cls_, "URIRepresentation", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ObjectIDState>(s.x[0]);
        const std::string host_part = st->store_uuid.empty() ? "temp" : st->store_uuid;
        const std::string id_part = st->temporary ? ("t" + std::to_string(-st->pk)) : ("p" + std::to_string(st->pk));
        const std::string uri = "x-coredata://" + host_part + "/" + st->entity_name + "/" + id_part;
        const auto str = cf.string(uri);
        const auto url = send1(objc.find_class("NSURL"), "URLWithString:", str);
        release(str);
        s.x[0] = url;
    });
    method(object_id_cls_, "isEqual:", [this](CpuState& s, GuestMemory&) {
        if (s.x[0] == s.x[2]) { s.x[0] = 1; return; }
        const auto a = objc.find_host_state<ObjectIDState>(s.x[0]);
        const auto b = s.x[2] ? objc.find_host_state<ObjectIDState>(s.x[2]) : nullptr;
        s.x[0] = (a && b && a->temporary == b->temporary && a->pk == b->pk && a->entity_name == b->entity_name &&
                  a->store_uuid == b->store_uuid)
                     ? 1
                     : 0;
    }, false, "B@:@");
    method(object_id_cls_, "hash", [this](CpuState& s, GuestMemory&) {
        const auto a = objc.host_state<ObjectIDState>(s.x[0]);
        s.x[0] = static_cast<Address>(static_cast<std::uint64_t>(a->pk) * 11400714819323198485ULL ^ (a->temporary ? 1ULL : 0ULL));
    }, false, "Q@:");
    method(object_id_cls_, "copyWithZone:", [this](CpuState& s, GuestMemory&) { s.x[0] = retain(s.x[0]); });
    method(object_id_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto st = objc.find_host_state<ObjectIDState>(s.x[0])) release(std::exchange(st->entity, 0));
        static_cast<void>(objc.send_super(s.x[0], object_id_cls_, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- NSPersistentStore ----
    store_cls_ = cls(core_data, "NSPersistentStore", "NSObject");
    method(store_cls_, "type", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.string(objc.host_state<StoreState>(s.x[0])->type));
    });
    method(store_cls_, "URL", [this](CpuState& s, GuestMemory&) { s.x[0] = objc.host_state<StoreState>(s.x[0])->url; });
    method(store_cls_, "options", [this](CpuState& s, GuestMemory&) { s.x[0] = objc.host_state<StoreState>(s.x[0])->options; });
    method(store_cls_, "persistentStoreCoordinator", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<StoreState>(s.x[0])->coordinator;
    });
    method(store_cls_, "configurationName", [this](CpuState& s, GuestMemory&) {
        const auto& c = objc.host_state<StoreState>(s.x[0])->configuration_name;
        s.x[0] = c.empty() ? 0 : bridge->autorelease(cf.string(c));
    });
    method(store_cls_, "identifier", [this](CpuState& s, GuestMemory&) {
        const auto ss = objc.host_state<StoreState>(s.x[0]);
        s.x[0] = bridge->autorelease(cf.string(ss->engine ? ss->engine->store_uuid() : ""));
    });
    method(store_cls_, "isReadOnly", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<StoreState>(s.x[0])->read_only ? 1 : 0;
    }, false, "B@:");
    method(store_cls_, "metadata", [this](CpuState& s, GuestMemory&) {
        const auto ss = objc.host_state<StoreState>(s.x[0]);
        if (!ss->engine) { s.x[0] = bridge->autorelease(cf.dictionary({})); return; }
        std::map<std::string, StoreValue> raw;
        {
            std::lock_guard lock(ss->mutex);
            raw = ss->engine->load_metadata();
        }
        std::vector<std::pair<Address, Address>> pairs;
        for (const auto& [k, v] : raw) {
            if (const auto gv = from_store_value(v, attr_undefined)) pairs.emplace_back(cf.string(k), gv);
        }
        const auto dict = cf.dictionary(pairs);
        for (const auto& [k, v] : pairs) { release(k); release(v); }
        s.x[0] = bridge->autorelease(dict);
    });
    method(store_cls_, "setMetadata:", [this](CpuState& s, GuestMemory&) {
        const auto ss = objc.host_state<StoreState>(s.x[0]);
        if (!ss->engine || ss->read_only || !s.x[2]) return;
        std::map<std::string, StoreValue> entries;
        for (const auto& [k, v] : cf.dictionary_entries(s.x[2])) {
            entries[text(k)] = to_store_value(v, attr_undefined);
        }
        std::lock_guard lock(ss->mutex);
        static_cast<void>(ss->engine->save_metadata(entries));
    }, false, "v@:@");
    method(store_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto ss = objc.find_host_state<StoreState>(s.x[0])) {
            if (ss->engine) ss->engine->close();
            release(std::exchange(ss->url, 0));
            release(std::exchange(ss->options, 0));
        }
        static_cast<void>(objc.send_super(s.x[0], store_cls_, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- NSPersistentStoreDescription ----
    store_desc_cls_ = cls(core_data, "NSPersistentStoreDescription", "NSObject");
    method(store_desc_cls_, "init", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], store_desc_cls_, objc.selector("init")).x0;
        if (self) objc.host_state<StoreDescriptionState>(self)->options = cf.dictionary({}, true);
        s.x[0] = self;
    });
    method(store_desc_cls_, "initWithURL:", [this](CpuState& s, GuestMemory&) {
        const auto self = send0(s.x[0], "init");
        if (self) {
            auto st = objc.host_state<StoreDescriptionState>(self);
            release(std::exchange(st->url, retain(s.x[2])));
        }
        s.x[0] = self;
    });
    method(store_desc_cls_, "persistentStoreDescriptionWithURL:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(send1(objc.allocate(store_desc_cls_), "initWithURL:", s.x[2]));
    }, true);
    method(store_desc_cls_, "type", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.string(objc.host_state<StoreDescriptionState>(s.x[0])->type));
    });
    method(store_desc_cls_, "setType:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<StoreDescriptionState>(s.x[0])->type = text(s.x[2]);
    }, false, "v@:@");
    method(store_desc_cls_, "URL", [this](CpuState& s, GuestMemory&) { s.x[0] = objc.host_state<StoreDescriptionState>(s.x[0])->url; });
    method(store_desc_cls_, "setURL:", [this](CpuState& s, GuestMemory&) {
        auto& slot = objc.host_state<StoreDescriptionState>(s.x[0])->url;
        release(std::exchange(slot, retain(s.x[2])));
    }, false, "v@:@");
    method(store_desc_cls_, "configuration", [this](CpuState& s, GuestMemory&) {
        const auto& c = objc.host_state<StoreDescriptionState>(s.x[0])->configuration;
        s.x[0] = c.empty() ? 0 : bridge->autorelease(cf.string(c));
    });
    method(store_desc_cls_, "setConfiguration:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<StoreDescriptionState>(s.x[0])->configuration = text(s.x[2]);
    }, false, "v@:@");
    method(store_desc_cls_, "options", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<StoreDescriptionState>(s.x[0])->options;
    });
    method(store_desc_cls_, "setOption:forKey:", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<StoreDescriptionState>(s.x[0]);
        if (!st->options) st->options = cf.dictionary({}, true);
        if (s.x[2]) static_cast<void>(send2(st->options, "setObject:forKey:", s.x[2], s.x[3]));
        else static_cast<void>(send1(st->options, "removeObjectForKey:", s.x[3]));
    }, false, "v@:@@");
    const auto desc_bool = [&](const char* getter, const char* setter, bool StoreDescriptionState::*field) {
        method(store_desc_cls_, getter, [this, field](CpuState& s, GuestMemory&) {
            s.x[0] = ((*objc.host_state<StoreDescriptionState>(s.x[0])).*field) ? 1 : 0;
        }, false, "B@:");
        method(store_desc_cls_, setter, [this, field](CpuState& s, GuestMemory&) {
            (*objc.host_state<StoreDescriptionState>(s.x[0])).*field = (s.x[2] & 0xff) != 0;
        }, false, "v@:B");
    };
    desc_bool("shouldAddStoreAsynchronously", "setShouldAddStoreAsynchronously:", &StoreDescriptionState::add_async);
    desc_bool("shouldMigrateStoreAutomatically", "setShouldMigrateStoreAutomatically:", &StoreDescriptionState::migrate_auto);
    desc_bool("shouldInferMappingModelAutomatically", "setShouldInferMappingModelAutomatically:", &StoreDescriptionState::infer_mapping);
    desc_bool("isReadOnly", "setReadOnly:", &StoreDescriptionState::read_only);
    method(store_desc_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto st = objc.find_host_state<StoreDescriptionState>(s.x[0])) {
            release(std::exchange(st->url, 0));
            release(std::exchange(st->options, 0));
        }
        static_cast<void>(objc.send_super(s.x[0], store_desc_cls_, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- NSPersistentStoreCoordinator ----
    coordinator_cls_ = cls(core_data, "NSPersistentStoreCoordinator", "NSObject");
    method(coordinator_cls_, "initWithManagedObjectModel:", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], coordinator_cls_, objc.selector("init")).x0;
        if (self) {
            auto st = objc.host_state<CoordinatorState>(self);
            st->model = retain(s.x[2]);
        }
        s.x[0] = self;
    });
    method(coordinator_cls_, "managedObjectModel", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<CoordinatorState>(s.x[0])->model;
    });
    method(coordinator_cls_, "persistentStores", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<CoordinatorState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        s.x[0] = bridge->autorelease(cf.array(st->stores));
    });
    const auto add_store_impl = [this](Address psc, std::string store_type, std::string config_name, Address url,
                                       Address options, GuestMemory& mem, Address error_out) -> Address {
        bool read_only = false;
        std::map<std::string, std::string> pragmas;
        if (options) {
            const auto ro_key = cf.string("NSReadOnlyPersistentStoreOption");
            if (const auto ro = cf.dictionary_value(options, ro_key)) read_only = (send0(ro, "boolValue") & 0xff) != 0;
            release(ro_key);
            const auto pr_key = cf.string("NSSQLitePragmasOption");
            if (const auto pr = cf.dictionary_value(options, pr_key)) {
                for (const auto& [k, v] : cf.dictionary_entries(pr)) pragmas[text(k)] = text(v);
            }
            release(pr_key);
        }
        const std::string host_path = host_path_for_url(url);
        const bool in_memory = (store_type == "InMemory") || host_path.empty() || host_path == "/dev/null";
        auto engine = std::make_shared<SqliteStore>();
        if (const auto err = engine->open(host_path, in_memory, read_only, pragmas); !err.empty()) {
            write_error(mem, error_out, err_persistent_store_open, "CoreData: failed to open store: " + err);
            return 0;
        }
        const auto store = objc.allocate(store_cls_);
        const auto ss = objc.host_state<StoreState>(store);
        ss->type = store_type.empty() ? "SQLite" : std::move(store_type);
        ss->url = retain(url);
        ss->options = retain(options);
        ss->coordinator = psc;
        ss->configuration_name = std::move(config_name);
        ss->read_only = read_only;
        ss->engine = std::move(engine);
        {
            const auto cs = objc.host_state<CoordinatorState>(psc);
            std::lock_guard lock(cs->mutex);
            cs->stores.push_back(store);   // coordinator owns +1
        }
        return store;
    };
    method(coordinator_cls_, "addPersistentStoreWithType:configuration:URL:options:error:",
           [this, add_store_impl](CpuState& s, GuestMemory& mem) {
               s.x[0] = add_store_impl(s.x[0], text(s.x[2]), text(s.x[3]), s.x[4], s.x[5], mem, s.x[6]);
           },
           false, "@@:@@@@^@");
    method(coordinator_cls_, "addPersistentStoreWithDescription:completionHandler:",
           [this, add_store_impl](CpuState& s, GuestMemory& mem) {
               const auto desc = s.x[2];
               const auto block = s.x[3];
               const auto ds = desc ? objc.find_host_state<StoreDescriptionState>(desc) : nullptr;
               if (!ds) {
                   if (block) {
                       const auto err = bridge->error(cocoa_error_domain, err_persistent_store_open, "Missing store description");
                       static_cast<void>(bridge->invoke_block(block, {desc, err}));
                       release(err);
                   }
                   return;
               }
               const auto err_slot = process.allocate_guest(8, 8);
               mem.write64(err_slot, 0);
               const auto options = ds->options ? cf.mutable_copy(ds->options) : cf.dictionary({}, true);
               if (ds->read_only) {
                   const auto k = cf.string("NSReadOnlyPersistentStoreOption");
                   const auto v = send1(objc.find_class("NSNumber"), "numberWithBool:", 1);
                   static_cast<void>(send2(options, "setObject:forKey:", v, k));
                   release(k);
               }
               const auto store = add_store_impl(s.x[0], ds->type, ds->configuration, ds->url, options, mem, err_slot);
               const auto err = mem.read64(err_slot);
               process.release_guest(err_slot);
               release(options);
               if (block) static_cast<void>(bridge->invoke_block(block, {desc, store ? 0 : err}));
           },
           false, "v@:@@?");
    method(coordinator_cls_, "removePersistentStore:error:", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<CoordinatorState>(s.x[0]);
        Address dropped{};
        {
            std::lock_guard lock(cs->mutex);
            auto it = std::find(cs->stores.begin(), cs->stores.end(), s.x[2]);
            if (it != cs->stores.end()) {
                dropped = *it;
                cs->stores.erase(it);
            }
        }
        if (dropped) {
            if (const auto ss = objc.find_host_state<StoreState>(dropped); ss && ss->engine) ss->engine->close();
            release(dropped);
            s.x[0] = 1;
        } else {
            s.x[0] = 0;
        }
    }, false, "B@:@^@");
    method(coordinator_cls_, "persistentStoreForURL:", [this](CpuState& s, GuestMemory&) {
        const auto target = host_path_for_url(s.x[2]);
        const auto cs = objc.host_state<CoordinatorState>(s.x[0]);
        std::lock_guard lock(cs->mutex);
        for (const auto st : cs->stores) {
            if (const auto ss = objc.find_host_state<StoreState>(st); ss && host_path_for_url(ss->url) == target) {
                s.x[0] = st;
                return;
            }
        }
        s.x[0] = 0;
    });
    method(coordinator_cls_, "managedObjectIDForURIRepresentation:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) { s.x[0] = 0; return; }
        const std::string uri = text(send0(s.x[2], "absoluteString"));
        constexpr std::string_view prefix = "x-coredata://";
        if (!uri.starts_with(prefix)) { s.x[0] = 0; return; }
        const auto rest = std::string_view(uri).substr(prefix.size());
        const auto slash1 = rest.find('/');
        if (slash1 == std::string_view::npos) { s.x[0] = 0; return; }
        const auto uuid = rest.substr(0, slash1);
        const auto after1 = rest.substr(slash1 + 1);
        const auto slash2 = after1.find('/');
        if (slash2 == std::string_view::npos) { s.x[0] = 0; return; }
        const auto entity_name = after1.substr(0, slash2);
        const auto pk_part = after1.substr(slash2 + 1);
        if (pk_part.size() < 2 || pk_part[0] != 'p') { s.x[0] = 0; return; }
        std::int64_t pk{};
        try { pk = std::stoll(std::string(pk_part.substr(1))); } catch (...) { s.x[0] = 0; return; }
        const auto cs = objc.host_state<CoordinatorState>(s.x[0]);
        const auto entity = find_entity_in_model(cs->model, entity_name);
        if (!entity) { s.x[0] = 0; return; }
        Address matched_store{};
        {
            std::lock_guard lock(cs->mutex);
            for (const auto st : cs->stores) {
                if (const auto ss = objc.find_host_state<StoreState>(st); ss && ss->engine && ss->engine->store_uuid() == uuid) {
                    matched_store = st;
                    break;
                }
            }
        }
        if (!matched_store) { s.x[0] = 0; return; }
        s.x[0] = bridge->autorelease(make_object_id(entity, matched_store, pk, false));
    });
    method(coordinator_cls_, "metadataForPersistentStore:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = s.x[2] ? send0(s.x[2], "metadata") : 0;
    });
    method(coordinator_cls_, "setMetadata:forPersistentStore:", [this](CpuState& s, GuestMemory&) {
        if (s.x[3]) static_cast<void>(send1(s.x[3], "setMetadata:", s.x[2]));
    }, false, "v@:@@");
    method(coordinator_cls_, "destroyPersistentStoreAtURL:withType:options:error:", [this](CpuState& s, GuestMemory&) {
        const auto host_path = host_path_for_url(s.x[2]);
        s.x[0] = host_path.empty() || SqliteStore::destroy_store_files(host_path) ? 1 : 0;
    }, false, "B@:@@@^@");
    method(coordinator_cls_, "performBlock:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        const auto block = bridge->block_copy(s.x[2]);
        bridge->dispatch_async(bridge->main_queue(), [this, block] {
            static_cast<void>(bridge->invoke_block(block, {}));
            bridge->block_release(block);
        });
    }, false, "v@:@?");
    method(coordinator_cls_, "performBlockAndWait:", [this](CpuState& s, GuestMemory&) {
        if (s.x[2]) static_cast<void>(bridge->invoke_block(s.x[2], {}));
    }, false, "v@:@?");
    method(coordinator_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto cs = objc.find_host_state<CoordinatorState>(s.x[0])) {
            for (const auto st : std::exchange(cs->stores, {})) release(st);
            release(std::exchange(cs->model, 0));
        }
        static_cast<void>(objc.send_super(s.x[0], coordinator_cls_, objc.selector("dealloc")));
    }, false, "v@:");
}

void CoreDataProvider::install_managed_object_and_fetch() {
    // ---- Mutable relationship proxy collections ----
    rel_set_proxy_cls_ = cls(core_data, "_AlchemyCoreDataRelationshipSet", "NSObject");
    rel_ordered_proxy_cls_ = cls(core_data, "_AlchemyCoreDataRelationshipOrderedSet", "NSObject");
    for (const auto& [proxy_cls, is_ordered] : std::initializer_list<std::pair<Address, bool>>{
             {rel_set_proxy_cls_, false}, {rel_ordered_proxy_cls_, true}}) {
        method(proxy_cls, "count", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            const auto ms = objc.find_host_state<ManagedObjectState>(ps->owner);
            if (!ms) { s.x[0] = 0; return; }
            const auto it = ms->rel_targets.find(ps->key);
            s.x[0] = it != ms->rel_targets.end() ? it->second.size() : 0;
        }, false, "Q@:");
        method(proxy_cls, "allObjects", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            const auto ms = objc.find_host_state<ManagedObjectState>(ps->owner);
            if (!ms) { s.x[0] = bridge->autorelease(cf.array({})); return; }
            const auto it = ms->rel_targets.find(ps->key);
            s.x[0] = bridge->autorelease(cf.array(it != ms->rel_targets.end() ? it->second : std::vector<Address>{}));
        });
        method(proxy_cls, "array", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            const auto ms = objc.find_host_state<ManagedObjectState>(ps->owner);
            if (!ms) { s.x[0] = bridge->autorelease(cf.array({})); return; }
            const auto it = ms->rel_targets.find(ps->key);
            s.x[0] = bridge->autorelease(cf.array(it != ms->rel_targets.end() ? it->second : std::vector<Address>{}));
        });
        method(proxy_cls, "containsObject:", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            const auto ms = objc.find_host_state<ManagedObjectState>(ps->owner);
            if (!ms) { s.x[0] = 0; return; }
            const auto it = ms->rel_targets.find(ps->key);
            s.x[0] = (it != ms->rel_targets.end() && std::find(it->second.begin(), it->second.end(), s.x[2]) != it->second.end())
                         ? 1
                         : 0;
        }, false, "B@:@");
        method(proxy_cls, "addObject:", [this, is_ordered](CpuState& s, GuestMemory&) {
            if (!s.x[2]) return;
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            const auto ms = objc.find_host_state<ManagedObjectState>(ps->owner);
            if (!ms) return;
            auto cur = ms->rel_targets[ps->key];
            if (std::find(cur.begin(), cur.end(), s.x[2]) != cur.end()) return;
            cur.push_back(s.x[2]);
            const auto col = is_ordered ? make_ordered_set(cur) : make_set(cur);
            set_managed_property(ps->owner, ps->key, col, true);
        }, false, "v@:@");
        method(proxy_cls, "removeObject:", [this, is_ordered](CpuState& s, GuestMemory&) {
            if (!s.x[2]) return;
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            const auto ms = objc.find_host_state<ManagedObjectState>(ps->owner);
            if (!ms) return;
            auto cur = ms->rel_targets[ps->key];
            if (std::erase(cur, s.x[2]) == 0) return;
            const auto col = is_ordered ? make_ordered_set(cur) : make_set(cur);
            set_managed_property(ps->owner, ps->key, col, true);
        }, false, "v@:@");
        method(proxy_cls, "removeAllObjects", [this, is_ordered](CpuState& s, GuestMemory&) {
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            const auto col = is_ordered ? make_ordered_set({}) : make_set({});
            set_managed_property(ps->owner, ps->key, col, true);
        }, false, "v@:");
        method(proxy_cls, "setSet:", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.host_state<RelProxyState>(s.x[0]);
            set_managed_property(ps->owner, ps->key, s.x[2], true);
        }, false, "v@:@");
        method(proxy_cls, "dealloc", [this, proxy_cls](CpuState& s, GuestMemory&) {
            if (const auto ps = objc.find_host_state<RelProxyState>(s.x[0])) release(std::exchange(ps->owner, 0));
            static_cast<void>(objc.send_super(s.x[0], proxy_cls, objc.selector("dealloc")));
        }, false, "v@:");
    }

    // ---- NSManagedObject ----
    managed_object_cls_ = cls(core_data, "NSManagedObject", "NSObject");
    method(managed_object_cls_, "initWithEntity:insertIntoManagedObjectContext:", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], managed_object_cls_, objc.selector("init")).x0;
        if (!self) { s.x[0] = 0; return; }
        const auto entity_obj = s.x[2];
        const auto ctx_obj = s.x[3];
        const auto self_cls = objc.object_class(self);
        bind_entity_dynamic_properties(self_cls, entity_obj);
        const auto ms = objc.host_state<ManagedObjectState>(self);
        ms->entity = retain(entity_obj);
        if (const auto es = entity_obj ? objc.find_host_state<EntityState>(entity_obj) : nullptr) ms->entity_name = es->name;
        ms->context = ctx_obj;
        ms->object_id = make_object_id(entity_obj, first_store_of(ctx_obj), next_temp_pk_.fetch_sub(1), true);
        for (const auto prop : all_entity_properties(entity_obj)) {
            const auto ps = objc.find_host_state<PropertyState>(prop);
            if (ps && !ps->is_relationship && ps->default_value) ms->values[ps->name] = retain(ps->default_value);
        }
        if (ctx_obj) {
            const auto cs = objc.host_state<ContextState>(ctx_obj);
            std::lock_guard lock(cs->mutex);
            cs->registered.push_back(retain(self));
            ms->inserted = true;
            cs->inserted.insert(self);
            static_cast<void>(send0(self, "awakeFromInsert"));
        }
        s.x[0] = self;
    });
    method(managed_object_cls_, "initWithContext:", [this](CpuState& s, GuestMemory&) {
        const auto ctx_obj = s.x[2];
        const auto cls_name_ptr = call(fill::libobjc, "_class_getName", {objc.object_class(s.x[0])});
        std::string cls_name;
        for (auto at = cls_name_ptr; cls_name.size() < 256; ++at) {
            const auto c = memory().read8(at);
            if (!c) break;
            cls_name.push_back(static_cast<char>(c));
        }
        const auto model = model_for_context(ctx_obj);
        Address matched_entity = find_entity_in_model(model, cls_name);
        if (!matched_entity && model) {
            if (const auto ms = objc.find_host_state<ModelState>(model)) {
                for (const auto e : ms->entities) {
                    if (const auto es = objc.find_host_state<EntityState>(e); es && es->managed_object_class_name == cls_name) {
                        matched_entity = e;
                        break;
                    }
                }
            }
        }
        s.x[0] = send2(s.x[0], "initWithEntity:insertIntoManagedObjectContext:", matched_entity, ctx_obj);
    });
    method(managed_object_cls_, "entity", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ManagedObjectState>(s.x[0])->entity;
    });
    method(managed_object_cls_, "managedObjectContext", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ManagedObjectState>(s.x[0])->context;
    });
    method(managed_object_cls_, "objectID", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ManagedObjectState>(s.x[0])->object_id;
    });
    method(managed_object_cls_, "isInserted", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ManagedObjectState>(s.x[0])->inserted ? 1 : 0;
    }, false, "B@:");
    method(managed_object_cls_, "isUpdated", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ManagedObjectState>(s.x[0])->updated ? 1 : 0;
    }, false, "B@:");
    method(managed_object_cls_, "isDeleted", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ManagedObjectState>(s.x[0])->deleted ? 1 : 0;
    }, false, "B@:");
    method(managed_object_cls_, "hasChanges", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.host_state<ManagedObjectState>(s.x[0]);
        s.x[0] = (ms->inserted || ms->updated || ms->deleted) ? 1 : 0;
    }, false, "B@:");
    method(managed_object_cls_, "isFault", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ManagedObjectState>(s.x[0])->fault ? 1 : 0;
    }, false, "B@:");
    method(managed_object_cls_, "valueForKey:", [this](CpuState& s, GuestMemory&) {
        const auto k = text(s.x[2]);
        const auto ms = objc.host_state<ManagedObjectState>(s.x[0]);
        if (find_property(ms->entity, k) || ms->values.contains(k) || ms->rel_targets.contains(k)) {
            s.x[0] = get_managed_property(s.x[0], k);
            return;
        }
        CallRegs super_args{};
        super_args.x[2] = s.x[2];
        s.x[0] = objc.send_super(s.x[0], managed_object_cls_, objc.selector("valueForKey:"), super_args).x0;
    });
    method(managed_object_cls_, "setValue:forKey:", [this](CpuState& s, GuestMemory&) {
        const auto k = text(s.x[3]);
        set_managed_property(s.x[0], k, s.x[2], true);
    }, false, "v@:@@");
    method(managed_object_cls_, "primitiveValueForKey:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = get_managed_property(s.x[0], text(s.x[2]));
    });
    method(managed_object_cls_, "setPrimitiveValue:forKey:", [this](CpuState& s, GuestMemory&) {
        set_managed_property(s.x[0], text(s.x[3]), s.x[2], false);
    }, false, "v@:@@");
    method(managed_object_cls_, "mutableSetValueForKey:", [this](CpuState& s, GuestMemory&) {
        const auto proxy = objc.allocate(rel_set_proxy_cls_);
        auto ps = objc.host_state<RelProxyState>(proxy);
        ps->owner = retain(s.x[0]);
        ps->key = text(s.x[2]);
        ps->ordered = false;
        s.x[0] = bridge->autorelease(proxy);
    });
    method(managed_object_cls_, "mutableOrderedSetValueForKey:", [this](CpuState& s, GuestMemory&) {
        const auto proxy = objc.allocate(rel_ordered_proxy_cls_);
        auto ps = objc.host_state<RelProxyState>(proxy);
        ps->owner = retain(s.x[0]);
        ps->key = text(s.x[2]);
        ps->ordered = true;
        s.x[0] = bridge->autorelease(proxy);
    });
    method(managed_object_cls_, "changedValues", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.host_state<ManagedObjectState>(s.x[0]);
        const auto null_obj = send0(objc.find_class("NSNull"), "null");
        std::vector<std::pair<Address, Address>> pairs;
        for (const auto& [k, cur] : ms->values) {
            const auto it = ms->committed_values.find(k);
            const auto prev = it != ms->committed_values.end() ? it->second : 0;
            const bool same = (cur == prev) || (cur && prev && cf.equal(cur, prev));
            if (!same) pairs.emplace_back(cf.string(k), retain(cur ? cur : null_obj));
        }
        const auto dict = cf.dictionary(pairs);
        for (const auto& [k, v] : pairs) { release(k); release(v); }
        s.x[0] = bridge->autorelease(dict);
    });
    method(managed_object_cls_, "changedValuesForCurrentEvent", [this](CpuState& s, GuestMemory&) {
        s.x[0] = send0(s.x[0], "changedValues");
    });
    method(managed_object_cls_, "committedValuesForKeys:", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.host_state<ManagedObjectState>(s.x[0]);
        const auto null_obj = send0(objc.find_class("NSNull"), "null");
        std::vector<std::string> keys;
        if (s.x[2]) {
            for (const auto k : cf.array_values(s.x[2])) keys.push_back(text(k));
        } else {
            for (const auto& [k, v] : ms->committed_values) { static_cast<void>(v); keys.push_back(k); }
        }
        std::vector<std::pair<Address, Address>> pairs;
        for (const auto& k : keys) {
            const auto it = ms->committed_values.find(k);
            const auto val = (it != ms->committed_values.end() && it->second) ? it->second : null_obj;
            pairs.emplace_back(cf.string(k), retain(val));
        }
        const auto dict = cf.dictionary(pairs);
        for (const auto& [k, v] : pairs) { release(k); release(v); }
        s.x[0] = bridge->autorelease(dict);
    });
    for (const auto* hook : {"awakeFromInsert", "awakeFromFetch", "willSave", "didSave", "prepareForDeletion"}) {
        method(managed_object_cls_, hook, [](CpuState&, GuestMemory&) {}, false, "v@:");
    }
    for (const auto* hook : {"willAccessValueForKey:", "didAccessValueForKey:"}) {
        method(managed_object_cls_, hook, [](CpuState&, GuestMemory&) {}, false, "v@:@");
    }
    for (const auto* val_sel : {"validateForInsert:", "validateForUpdate:", "validateForDelete:"}) {
        method(managed_object_cls_, val_sel, [this](CpuState& s, GuestMemory& mem) {
            s.x[0] = validate_object(s.x[0], mem, s.x[2]) ? 1 : 0;
        }, false, "B@:^@");
    }
    method(managed_object_cls_, "resolveInstanceMethod:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2] || s.x[0] == managed_object_cls_) { s.x[0] = 0; return; }
        const auto name_ptr = call(fill::libobjc, "_sel_getName", {s.x[2]});
        std::string sel_name;
        for (auto at = name_ptr; sel_name.size() < 256; ++at) {
            const auto c = memory().read8(at);
            if (!c) break;
            sel_name.push_back(static_cast<char>(c));
        }
        if (sel_name.empty()) { s.x[0] = 0; return; }
        std::string prop_name;
        if (sel_name.starts_with("set") && sel_name.size() > 4 && sel_name.back() == ':' &&
            std::count(sel_name.begin(), sel_name.end(), ':') == 1) {
            prop_name = sel_name.substr(3, sel_name.size() - 4);
            prop_name[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(prop_name[0])));
        } else if (sel_name.find(':') == std::string::npos) {
            prop_name = sel_name;
        } else {
            s.x[0] = 0;
            return;
        }
        bind_dynamic_property(s.x[0], prop_name);
        s.x[0] = 1;
    }, true, "B@::");
    method(managed_object_cls_, "fetchRequest", [this](CpuState& s, GuestMemory&) {
        const auto name_ptr = call(fill::libobjc, "_class_getName", {s.x[0]});
        std::string cls_name;
        for (auto at = name_ptr; cls_name.size() < 256; ++at) {
            const auto c = memory().read8(at);
            if (!c) break;
            cls_name.push_back(static_cast<char>(c));
        }
        const auto name_cf = cf.string(cls_name);
        s.x[0] = send1(fetch_request_cls_, "fetchRequestWithEntityName:", name_cf);
        release(name_cf);
    }, true);
    method(managed_object_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto ms = objc.find_host_state<ManagedObjectState>(s.x[0])) {
            release(std::exchange(ms->entity, 0));
            release(std::exchange(ms->object_id, 0));
            for (const auto& [k, v] : std::exchange(ms->values, {})) { static_cast<void>(k); release(v); }
            for (const auto& [k, v] : std::exchange(ms->committed_values, {})) { static_cast<void>(k); release(v); }
            ms->rel_targets.clear();
            ms->committed_rel_targets.clear();
        }
        static_cast<void>(objc.send_super(s.x[0], managed_object_cls_, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- NSFetchRequest ----
    fetch_request_cls_ = cls(core_data, "NSFetchRequest", "NSObject");
    method(fetch_request_cls_, "initWithEntityName:", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], fetch_request_cls_, objc.selector("init")).x0;
        if (self) objc.host_state<FetchRequestState>(self)->entity_name = text(s.x[2]);
        s.x[0] = self;
    });
    method(fetch_request_cls_, "fetchRequestWithEntityName:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(send1(objc.allocate(fetch_request_cls_), "initWithEntityName:", s.x[2]));
    }, true);
    method(fetch_request_cls_, "entity", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<FetchRequestState>(s.x[0])->entity;
    });
    method(fetch_request_cls_, "setEntity:", [this](CpuState& s, GuestMemory&) {
        const auto fr = objc.host_state<FetchRequestState>(s.x[0]);
        release(std::exchange(fr->entity, retain(s.x[2])));
        if (const auto es = s.x[2] ? objc.find_host_state<EntityState>(s.x[2]) : nullptr) fr->entity_name = es->name;
    }, false, "v@:@");
    method(fetch_request_cls_, "entityName", [this](CpuState& s, GuestMemory&) {
        const auto& n = objc.host_state<FetchRequestState>(s.x[0])->entity_name;
        s.x[0] = n.empty() ? 0 : bridge->autorelease(cf.string(n));
    });
    const auto fr_obj = [&](const char* g, const char* set_sel, Address FetchRequestState::*field) {
        method(fetch_request_cls_, g, [this, field](CpuState& s, GuestMemory&) {
            s.x[0] = (*objc.host_state<FetchRequestState>(s.x[0])).*field;
        });
        method(fetch_request_cls_, set_sel, [this, field](CpuState& s, GuestMemory&) {
            auto& slot = (*objc.host_state<FetchRequestState>(s.x[0])).*field;
            release(std::exchange(slot, retain(s.x[2])));
        }, false, "v@:@");
    };
    fr_obj("predicate", "setPredicate:", &FetchRequestState::predicate);
    fr_obj("sortDescriptors", "setSortDescriptors:", &FetchRequestState::sort_descriptors);
    fr_obj("propertiesToFetch", "setPropertiesToFetch:", &FetchRequestState::properties_to_fetch);
    fr_obj("relationshipKeyPathsForPrefetching", "setRelationshipKeyPathsForPrefetching:", &FetchRequestState::prefetch_key_paths);
    const auto fr_u64 = [&](const char* g, const char* set_sel, std::uint64_t FetchRequestState::*field) {
        method(fetch_request_cls_, g, [this, field](CpuState& s, GuestMemory&) {
            s.x[0] = (*objc.host_state<FetchRequestState>(s.x[0])).*field;
        }, false, "Q@:");
        method(fetch_request_cls_, set_sel, [this, field](CpuState& s, GuestMemory&) {
            (*objc.host_state<FetchRequestState>(s.x[0])).*field = s.x[2];
        }, false, "v@:Q");
    };
    fr_u64("fetchLimit", "setFetchLimit:", &FetchRequestState::fetch_limit);
    fr_u64("fetchOffset", "setFetchOffset:", &FetchRequestState::fetch_offset);
    fr_u64("fetchBatchSize", "setFetchBatchSize:", &FetchRequestState::fetch_batch_size);
    fr_u64("resultType", "setResultType:", &FetchRequestState::result_type);
    const auto fr_bool = [&](const char* g, const char* set_sel, bool FetchRequestState::*field) {
        method(fetch_request_cls_, g, [this, field](CpuState& s, GuestMemory&) {
            s.x[0] = ((*objc.host_state<FetchRequestState>(s.x[0])).*field) ? 1 : 0;
        }, false, "B@:");
        method(fetch_request_cls_, set_sel, [this, field](CpuState& s, GuestMemory&) {
            (*objc.host_state<FetchRequestState>(s.x[0])).*field = (s.x[2] & 0xff) != 0;
        }, false, "v@:B");
    };
    fr_bool("returnsDistinctResults", "setReturnsDistinctResults:", &FetchRequestState::returns_distinct);
    fr_bool("includesSubentities", "setIncludesSubentities:", &FetchRequestState::includes_subentities);
    fr_bool("includesPendingChanges", "setIncludesPendingChanges:", &FetchRequestState::includes_pending_changes);
    fr_bool("returnsObjectsAsFaults", "setReturnsObjectsAsFaults:", &FetchRequestState::returns_objects_as_faults);
    method(fetch_request_cls_, "copyWithZone:", [this](CpuState& s, GuestMemory&) {
        const auto src = objc.host_state<FetchRequestState>(s.x[0]);
        const auto copy = objc.allocate(fetch_request_cls_);
        const auto dst = objc.host_state<FetchRequestState>(copy);
        *dst = *src;
        dst->entity = retain(src->entity);
        dst->predicate = retain(src->predicate);
        dst->sort_descriptors = retain(src->sort_descriptors);
        dst->properties_to_fetch = retain(src->properties_to_fetch);
        dst->prefetch_key_paths = retain(src->prefetch_key_paths);
        s.x[0] = copy;
    });
    method(fetch_request_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto fr = objc.find_host_state<FetchRequestState>(s.x[0])) {
            release(std::exchange(fr->entity, 0));
            release(std::exchange(fr->predicate, 0));
            release(std::exchange(fr->sort_descriptors, 0));
            release(std::exchange(fr->properties_to_fetch, 0));
            release(std::exchange(fr->prefetch_key_paths, 0));
        }
        static_cast<void>(objc.send_super(s.x[0], fetch_request_cls_, objc.selector("dealloc")));
    }, false, "v@:");
}

void CoreDataProvider::install_context_and_container() {
    // ---- NSManagedObjectContext ----
    context_cls_ = cls(core_data, "NSManagedObjectContext", "NSObject");
    method(context_cls_, "init", [this](CpuState& s, GuestMemory&) {
        s.x[0] = send1(s.x[0], "initWithConcurrencyType:", 2);
    });
    method(context_cls_, "initWithConcurrencyType:", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], context_cls_, objc.selector("init")).x0;
        if (self) {
            const auto cs = objc.host_state<ContextState>(self);
            cs->concurrency_type = static_cast<std::int64_t>(s.x[2]);
            cs->merge_policy = retain(send0(merge_policy_cls_, "errorMergePolicy"));
        }
        s.x[0] = self;
    }, false, "@@:Q");
    method(context_cls_, "concurrencyType", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<Address>(objc.host_state<ContextState>(s.x[0])->concurrency_type);
    }, false, "Q@:");
    const auto ctx_obj_prop = [&](const char* g, const char* set_sel, Address ContextState::*field) {
        method(context_cls_, g, [this, field](CpuState& s, GuestMemory&) {
            s.x[0] = (*objc.host_state<ContextState>(s.x[0])).*field;
        });
        method(context_cls_, set_sel, [this, field](CpuState& s, GuestMemory&) {
            auto& slot = (*objc.host_state<ContextState>(s.x[0])).*field;
            release(std::exchange(slot, retain(s.x[2])));
        }, false, "v@:@");
    };
    ctx_obj_prop("persistentStoreCoordinator", "setPersistentStoreCoordinator:", &ContextState::coordinator);
    ctx_obj_prop("parentContext", "setParentContext:", &ContextState::parent_context);
    ctx_obj_prop("name", "setName:", &ContextState::name);
    ctx_obj_prop("undoManager", "setUndoManager:", &ContextState::undo_manager);
    ctx_obj_prop("mergePolicy", "setMergePolicy:", &ContextState::merge_policy);
    method(context_cls_, "automaticallyMergesChangesFromParent", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ContextState>(s.x[0])->auto_merge_from_parent ? 1 : 0;
    }, false, "B@:");
    method(context_cls_, "setAutomaticallyMergesChangesFromParent:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<ContextState>(s.x[0])->auto_merge_from_parent = (s.x[2] & 0xff) != 0;
    }, false, "v@:B");
    method(context_cls_, "insertedObjects", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::vector<Address> items;
        { std::lock_guard lock(cs->mutex); items.assign(cs->inserted.begin(), cs->inserted.end()); }
        s.x[0] = make_set(items);
    });
    method(context_cls_, "updatedObjects", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::vector<Address> items;
        { std::lock_guard lock(cs->mutex); items.assign(cs->updated.begin(), cs->updated.end()); }
        s.x[0] = make_set(items);
    });
    method(context_cls_, "deletedObjects", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::vector<Address> items;
        { std::lock_guard lock(cs->mutex); items.assign(cs->deleted.begin(), cs->deleted.end()); }
        s.x[0] = make_set(items);
    });
    method(context_cls_, "registeredObjects", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::vector<Address> items;
        { std::lock_guard lock(cs->mutex); items = cs->registered; }
        s.x[0] = make_set(items);
    });
    method(context_cls_, "hasChanges", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::lock_guard lock(cs->mutex);
        s.x[0] = (!cs->inserted.empty() || !cs->updated.empty() || !cs->deleted.empty()) ? 1 : 0;
    }, false, "B@:");
    method(context_cls_, "insertObject:", [this](CpuState& s, GuestMemory&) {
        const auto obj = s.x[2];
        if (!obj) return;
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        const auto ms = objc.host_state<ManagedObjectState>(obj);
        ms->context = s.x[0];
        ms->inserted = true;
        ms->deleted = false;
        std::lock_guard lock(cs->mutex);
        if (std::find(cs->registered.begin(), cs->registered.end(), obj) == cs->registered.end())
            cs->registered.push_back(retain(obj));
        cs->inserted.insert(obj);
        cs->deleted.erase(obj);
    }, false, "v@:@");
    method(context_cls_, "deleteObject:", [this](CpuState& s, GuestMemory&) {
        const auto obj = s.x[2];
        if (!obj) return;
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        const auto ms = objc.host_state<ManagedObjectState>(obj);
        if (ms->deleted) return;
        ms->deleted = true;
        static_cast<void>(send0(obj, "prepareForDeletion"));
        std::lock_guard lock(cs->mutex);
        cs->deleted.insert(obj);
    }, false, "v@:@");
    method(context_cls_, "objectRegisteredForID:", [this](CpuState& s, GuestMemory&) {
        const auto oid = s.x[2];
        if (!oid) { s.x[0] = 0; return; }
        const auto oid_st = objc.find_host_state<ObjectIDState>(oid);
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::lock_guard lock(cs->mutex);
        if (oid_st && !oid_st->temporary && oid_st->pk > 0) {
            if (const auto it = cs->by_pk.find(oid_st->pk); it != cs->by_pk.end()) { s.x[0] = it->second; return; }
        }
        for (const auto obj : cs->registered) {
            const auto ms = objc.find_host_state<ManagedObjectState>(obj);
            if (ms && ms->object_id && (send1(ms->object_id, "isEqual:", oid) & 0xff)) { s.x[0] = obj; return; }
        }
        s.x[0] = 0;
    });
    method(context_cls_, "existingObjectWithID:error:", [this](CpuState& s, GuestMemory& mem) {
        if (const auto existing = send1(s.x[0], "objectRegisteredForID:", s.x[2])) { s.x[0] = existing; return; }
        const auto oid_st = s.x[2] ? objc.find_host_state<ObjectIDState>(s.x[2]) : nullptr;
        if (!oid_st || oid_st->temporary || oid_st->pk <= 0) {
            write_error(mem, s.x[3], err_managed_object_referential_integrity, "CoreData: object ID not found");
            s.x[0] = 0;
            return;
        }
        const auto store = oid_st->persistent_store ? oid_st->persistent_store : first_store_of(s.x[0]);
        std::set<std::int64_t> seen;
        const auto hydrated = hydrate_pk(s.x[0], store, oid_st->pk, seen);
        if (!hydrated) write_error(mem, s.x[3], err_managed_object_referential_integrity, "CoreData: object not found in store");
        s.x[0] = hydrated;
    }, false, "@@:@^@");
    method(context_cls_, "objectWithID:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = send2(s.x[0], "existingObjectWithID:error:", s.x[2], 0);
    });
    method(context_cls_, "obtainPermanentIDsForObjects:error:", [this](CpuState& s, GuestMemory& mem) {
        const auto store = first_store_of(s.x[0]);
        const auto ss = store ? objc.find_host_state<StoreState>(store) : nullptr;
        if (!ss || !ss->engine) {
            write_error(mem, s.x[3], err_persistent_store_open, "CoreData: no persistent store for permanent IDs");
            s.x[0] = 0;
            return;
        }
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        for (const auto obj : cf.array_values(s.x[2])) {
            const auto ms = objc.find_host_state<ManagedObjectState>(obj);
            const auto oid_st = ms && ms->object_id ? objc.find_host_state<ObjectIDState>(ms->object_id) : nullptr;
            if (!oid_st || !oid_st->temporary) continue;
            std::string err;
            std::int64_t pk{};
            {
                std::lock_guard lock(ss->mutex);
                pk = ss->engine->allocate_pk(ms->entity_name, &err);
            }
            if (pk <= 0) {
                write_error(mem, s.x[3], err_persistent_store_save, "CoreData: failed to allocate PK: " + err);
                s.x[0] = 0;
                return;
            }
            oid_st->pk = pk;
            oid_st->temporary = false;
            oid_st->persistent_store = store;
            oid_st->store_uuid = ss->engine->store_uuid();
            std::lock_guard lock(cs->mutex);
            cs->by_pk[pk] = obj;
        }
        s.x[0] = 1;
    }, false, "B@:@^@");

    // Shared fetch helper returning matched managed objects (already filtered & sorted & sliced).
    const auto run_fetch_objects = [this](Address ctx_obj, Address req_obj) -> std::vector<Address> {
        const auto fr = req_obj ? objc.find_host_state<FetchRequestState>(req_obj) : nullptr;
        if (!fr) return {};
        const auto model = model_for_context(ctx_obj);
        Address entity = fr->entity;
        if (!entity && !fr->entity_name.empty()) entity = find_entity_in_model(model, fr->entity_name);
        std::vector<std::string> target_entities;
        if (entity) {
            collect_subentity_names(model, entity, fr->includes_subentities, target_entities);
        } else if (!fr->entity_name.empty()) {
            target_entities.push_back(fr->entity_name);
        }
        if (target_entities.empty()) return {};
        std::set<std::string> entity_set(target_entities.begin(), target_entities.end());

        // Hydrate matching rows from all stores.
        const auto psc = coordinator_for_context(ctx_obj);
        std::vector<Address> stores;
        if (const auto ps = psc ? objc.find_host_state<CoordinatorState>(psc) : nullptr) {
            std::lock_guard lock(ps->mutex);
            stores = ps->stores;
        }
        std::vector<Address> candidates;
        std::set<Address> seen_objs;
        std::set<std::int64_t> seen_pks;
        for (const auto st : stores) {
            const auto ss = objc.find_host_state<StoreState>(st);
            if (!ss || !ss->engine) continue;
            std::vector<std::pair<std::int64_t, std::string>> rows;
            {
                std::lock_guard lock(ss->mutex);
                rows = ss->engine->list_objects(target_entities);
            }
            for (const auto& [pk, ename] : rows) {
                static_cast<void>(ename);
                if (const auto obj = hydrate_pk(ctx_obj, st, pk, seen_pks)) {
                    const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                    if (ms && ms->deleted && fr->includes_pending_changes) continue;
                    if (seen_objs.insert(obj).second) candidates.push_back(obj);
                }
            }
        }
        // Merge in-context inserted objects if includesPendingChanges.
        if (fr->includes_pending_changes) {
            const auto cs = objc.host_state<ContextState>(ctx_obj);
            std::vector<Address> pending_ins;
            { std::lock_guard lock(cs->mutex); pending_ins.assign(cs->inserted.begin(), cs->inserted.end()); }
            for (const auto obj : pending_ins) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms || ms->deleted || !entity_set.contains(ms->entity_name)) continue;
                if (seen_objs.insert(obj).second) candidates.push_back(obj);
            }
        }

        // Filter with NSPredicate.
        if (fr->predicate) {
            std::vector<Address> filtered;
            for (const auto obj : candidates) {
                if (send1(fr->predicate, "evaluateWithObject:", obj) & 0xff) filtered.push_back(obj);
            }
            candidates = std::move(filtered);
        }

        // Sort with NSSortDescriptors.
        if (fr->sort_descriptors && !cf.array_values(fr->sort_descriptors).empty()) {
            const auto arr = cf.array(candidates);
            const auto sorted = send1(arr, "sortedArrayUsingDescriptors:", fr->sort_descriptors);
            candidates = cf.array_values(sorted);
            release(arr);
        }

        // Offset & limit.
        if (fr->fetch_offset > 0) {
            if (fr->fetch_offset >= candidates.size()) candidates.clear();
            else candidates.erase(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(fr->fetch_offset));
        }
        if (fr->fetch_limit > 0 && candidates.size() > fr->fetch_limit) {
            candidates.resize(static_cast<std::size_t>(fr->fetch_limit));
        }
        return candidates;
    };

    method(context_cls_, "executeFetchRequest:error:", [this, run_fetch_objects](CpuState& s, GuestMemory&) {
        const auto fr = s.x[2] ? objc.find_host_state<FetchRequestState>(s.x[2]) : nullptr;
        if (!fr) { s.x[0] = bridge->autorelease(cf.array({})); return; }
        const auto objects = run_fetch_objects(s.x[0], s.x[2]);
        if (fr->result_type == result_type_count) {
            const auto n = send1(objc.find_class("NSNumber"), "numberWithUnsignedLongLong:", objects.size());
            s.x[0] = bridge->autorelease(cf.array(std::vector<Address>{n}));
            return;
        }
        if (fr->result_type == result_type_object_id) {
            std::vector<Address> ids;
            ids.reserve(objects.size());
            for (const auto obj : objects) {
                if (const auto ms = objc.find_host_state<ManagedObjectState>(obj); ms && ms->object_id) ids.push_back(ms->object_id);
            }
            s.x[0] = bridge->autorelease(cf.array(ids));
            return;
        }
        if (fr->result_type == result_type_dictionary) {
            std::vector<std::string> requested_keys;
            if (fr->properties_to_fetch) {
                for (const auto item : cf.array_values(fr->properties_to_fetch)) {
                    if (cf.kind(item) == ObjectKind::string) requested_keys.push_back(text(item));
                    else if (const auto ps = objc.find_host_state<PropertyState>(item)) requested_keys.push_back(ps->name);
                }
            }
            std::vector<Address> dicts;
            for (const auto obj : objects) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms) continue;
                std::vector<std::string> keys = requested_keys;
                if (keys.empty()) {
                    for (const auto prop : all_entity_properties(ms->entity)) {
                        const auto ps = objc.find_host_state<PropertyState>(prop);
                        if (ps && !ps->is_relationship) keys.push_back(ps->name);
                    }
                }
                std::vector<std::pair<Address, Address>> pairs;
                for (const auto& k : keys) {
                    if (const auto v = get_managed_property(obj, k)) pairs.emplace_back(cf.string(k), retain(v));
                }
                const auto d = cf.dictionary(pairs);
                for (const auto& [k, v] : pairs) { release(k); release(v); }
                bool duplicate = false;
                if (fr->returns_distinct) {
                    for (const auto prev : dicts) {
                        if (cf.equal(prev, d)) { duplicate = true; break; }
                    }
                }
                if (!duplicate) dicts.push_back(d);
                else release(d);
            }
            const auto arr = cf.array(dicts);
            for (const auto d : dicts) release(d);
            s.x[0] = bridge->autorelease(arr);
            return;
        }
        s.x[0] = bridge->autorelease(cf.array(objects));
    }, false, "@@:@^@");

    method(context_cls_, "countForFetchRequest:error:", [run_fetch_objects](CpuState& s, GuestMemory&) {
        s.x[0] = run_fetch_objects(s.x[0], s.x[2]).size();
    }, false, "Q@:@^@");

    method(context_cls_, "processPendingChanges", [this](CpuState& s, GuestMemory& mem) {
        static_cast<void>(propagate_deletions(s.x[0], mem, 0));
    }, false, "v@:");

    method(context_cls_, "save:", [this](CpuState& s, GuestMemory& mem) {
        const auto ctx = s.x[0];
        const auto err_out = s.x[2];
        const auto cs = objc.host_state<ContextState>(ctx);

        // Expand deletions & check Deny rules first.
        if (!propagate_deletions(ctx, mem, err_out)) { s.x[0] = 0; return; }

        std::vector<Address> ins_list, upd_list, del_list;
        {
            std::lock_guard lock(cs->mutex);
            ins_list.assign(cs->inserted.begin(), cs->inserted.end());
            upd_list.assign(cs->updated.begin(), cs->updated.end());
            del_list.assign(cs->deleted.begin(), cs->deleted.end());
        }
        if (ins_list.empty() && upd_list.empty() && del_list.empty()) { s.x[0] = 1; return; }

        // Lifecycle willSave + validation.
        for (const auto obj : ins_list) {
            const auto ms = objc.find_host_state<ManagedObjectState>(obj);
            if (ms && ms->deleted) continue;
            static_cast<void>(send0(obj, "willSave"));
            if (!(send1(obj, "validateForInsert:", err_out) & 0xff)) { s.x[0] = 0; return; }
        }
        for (const auto obj : upd_list) {
            const auto ms = objc.find_host_state<ManagedObjectState>(obj);
            if (ms && ms->deleted) continue;
            static_cast<void>(send0(obj, "willSave"));
            if (!(send1(obj, "validateForUpdate:", err_out) & 0xff)) { s.x[0] = 0; return; }
        }

        post_context_notification("NSManagedObjectContextWillSaveNotification", ctx, {}, {}, {});

        const auto store = first_store_of(ctx);
        const auto ss = store ? objc.find_host_state<StoreState>(store) : nullptr;
        if (!ss || !ss->engine) {
            write_error(mem, err_out, err_persistent_store_open, "CoreData: no persistent store attached to context");
            s.x[0] = 0;
            return;
        }
        if (ss->read_only) {
            write_error(mem, err_out, err_persistent_store_save, "CoreData: persistent store is read-only");
            s.x[0] = 0;
            return;
        }

        // Persist inside a single ACID SQLite transaction.
        {
            std::lock_guard lock(ss->mutex);
            if (const auto err = ss->engine->begin_transaction(); !err.empty()) {
                write_error(mem, err_out, err_persistent_store_save, "CoreData: transaction begin failed: " + err);
                s.x[0] = 0;
                return;
            }
            // Pass 1: assign permanent PKs to all surviving inserted objects so cross-references know every PK.
            for (const auto obj : ins_list) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms || ms->deleted) continue;
                const auto oid_st = objc.host_state<ObjectIDState>(ms->object_id);
                if (oid_st->temporary) {
                    std::string err;
                    const auto pk = ss->engine->allocate_pk(ms->entity_name, &err);
                    if (pk <= 0) {
                        ss->engine->rollback_transaction();
                        write_error(mem, err_out, err_persistent_store_save, "CoreData: allocate_pk failed: " + err);
                        s.x[0] = 0;
                        return;
                    }
                    oid_st->pk = pk;
                    oid_st->temporary = false;
                    oid_st->persistent_store = store;
                    oid_st->store_uuid = ss->engine->store_uuid();
                    std::lock_guard ctx_lock(cs->mutex);
                    cs->by_pk[pk] = obj;
                }
            }
            // Pass 2: upsert all surviving inserted and updated objects.
            std::set<Address> to_upsert;
            for (const auto obj : ins_list) to_upsert.insert(obj);
            for (const auto obj : upd_list) to_upsert.insert(obj);
            for (const auto obj : to_upsert) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms || ms->deleted) continue;
                const auto oid_st = objc.host_state<ObjectIDState>(ms->object_id);
                StoredRow row;
                row.pk = oid_st->pk;
                row.entity = ms->entity_name;
                for (const auto prop : all_entity_properties(ms->entity)) {
                    const auto ps = objc.find_host_state<PropertyState>(prop);
                    if (!ps || ps->transient) continue;
                    if (ps->is_relationship) {
                        if (const auto it = ms->rel_targets.find(ps->name); it != ms->rel_targets.end()) {
                            auto& dst_pks = row.relationships[ps->name];
                            for (const auto target : it->second) {
                                const auto tms = objc.find_host_state<ManagedObjectState>(target);
                                if (!tms || tms->deleted || !tms->object_id) continue;
                                const auto toid = objc.find_host_state<ObjectIDState>(tms->object_id);
                                if (toid && !toid->temporary && toid->pk > 0) dst_pks.push_back(toid->pk);
                            }
                        }
                    } else {
                        if (const auto it = ms->values.find(ps->name); it != ms->values.end() && it->second) {
                            row.attributes[ps->name] = to_store_value(it->second, ps->attribute_type);
                        }
                    }
                }
                // Also persist any dynamic/unmodeled attribute keys set via setValue:forKey:.
                for (const auto& [k, val] : ms->values) {
                    if (!val || row.attributes.contains(k)) continue;
                    if (!find_property(ms->entity, k)) row.attributes[k] = to_store_value(val, attr_undefined);
                }
                if (const auto err = ss->engine->upsert_object(row); !err.empty()) {
                    ss->engine->rollback_transaction();
                    write_error(mem, err_out, err_persistent_store_save, "CoreData: upsert failed: " + err);
                    s.x[0] = 0;
                    return;
                }
            }
            // Pass 3: delete removed objects that had permanent PKs.
            for (const auto obj : del_list) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms || !ms->object_id) continue;
                const auto oid_st = objc.find_host_state<ObjectIDState>(ms->object_id);
                if (oid_st && !oid_st->temporary && oid_st->pk > 0) {
                    if (const auto err = ss->engine->delete_object(oid_st->pk); !err.empty()) {
                        ss->engine->rollback_transaction();
                        write_error(mem, err_out, err_persistent_store_save, "CoreData: delete failed: " + err);
                        s.x[0] = 0;
                        return;
                    }
                }
            }
            if (const auto err = ss->engine->commit_transaction(); !err.empty()) {
                ss->engine->rollback_transaction();
                write_error(mem, err_out, err_persistent_store_save, "CoreData: commit failed: " + err);
                s.x[0] = 0;
                return;
            }
        }

        // Update in-memory flags & snapshots, detach deleted objects, fire lifecycle & notifications.
        std::vector<Address> final_ins, final_upd, final_del;
        std::vector<Address> to_release;
        {
            std::lock_guard lock(cs->mutex);
            for (const auto obj : ins_list) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms || ms->deleted) continue;
                ms->inserted = false;
                ms->updated = false;
                snapshot_committed(*ms);
                final_ins.push_back(obj);
            }
            for (const auto obj : upd_list) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms || ms->deleted || std::find(final_ins.begin(), final_ins.end(), obj) != final_ins.end()) continue;
                ms->updated = false;
                snapshot_committed(*ms);
                final_upd.push_back(obj);
            }
            for (const auto obj : del_list) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (ms && ms->object_id) {
                    if (const auto oid_st = objc.find_host_state<ObjectIDState>(ms->object_id); oid_st && !oid_st->temporary)
                        cs->by_pk.erase(oid_st->pk);
                }
                final_del.push_back(obj);
                if (std::erase(cs->registered, obj) > 0) to_release.push_back(obj);
            }
            cs->inserted.clear();
            cs->updated.clear();
            cs->deleted.clear();
        }
        for (const auto obj : final_ins) static_cast<void>(send0(obj, "didSave"));
        for (const auto obj : final_upd) static_cast<void>(send0(obj, "didSave"));
        post_context_notification("NSManagedObjectContextObjectsDidChangeNotification", ctx, final_ins, final_upd, final_del);
        post_context_notification("NSManagedObjectContextDidSaveNotification", ctx, final_ins, final_upd, final_del);
        for (const auto obj : to_release) release(obj);
        s.x[0] = 1;
    }, false, "B@:^@");

    method(context_cls_, "rollback", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::vector<Address> drop_inserted;
        {
            std::lock_guard lock(cs->mutex);
            for (const auto obj : cs->inserted) {
                if (std::erase(cs->registered, obj) > 0) drop_inserted.push_back(obj);
                if (const auto ms = objc.find_host_state<ManagedObjectState>(obj)) {
                    ms->inserted = ms->updated = ms->deleted = false;
                    ms->context = 0;
                }
            }
            for (const auto obj : cs->registered) {
                const auto ms = objc.find_host_state<ManagedObjectState>(obj);
                if (!ms) continue;
                ms->updated = false;
                ms->deleted = false;
                for (const auto& [k, v] : std::exchange(ms->values, {})) { static_cast<void>(k); release(v); }
                for (const auto& [k, v] : ms->committed_values) ms->values[k] = retain(v);
                ms->rel_targets = ms->committed_rel_targets;
            }
            cs->inserted.clear();
            cs->updated.clear();
            cs->deleted.clear();
        }
        for (const auto obj : drop_inserted) release(obj);
    }, false, "v@:");

    method(context_cls_, "reset", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::vector<Address> dropped;
        {
            std::lock_guard lock(cs->mutex);
            dropped = std::exchange(cs->registered, {});
            cs->by_pk.clear();
            cs->inserted.clear();
            cs->updated.clear();
            cs->deleted.clear();
        }
        for (const auto obj : dropped) {
            if (const auto ms = objc.find_host_state<ManagedObjectState>(obj)) ms->context = 0;
            release(obj);
        }
    }, false, "v@:");

    method(context_cls_, "refreshObject:mergeChanges:", [this](CpuState& s, GuestMemory&) {
        const auto obj = s.x[2];
        const bool merge = (s.x[3] & 0xff) != 0;
        const auto ms = obj ? objc.find_host_state<ManagedObjectState>(obj) : nullptr;
        if (!ms || merge) return;
        const auto oid_st = ms->object_id ? objc.find_host_state<ObjectIDState>(ms->object_id) : nullptr;
        if (!oid_st || oid_st->temporary || oid_st->pk <= 0) return;
        const auto store = oid_st->persistent_store ? oid_st->persistent_store : first_store_of(s.x[0]);
        const auto ss = store ? objc.find_host_state<StoreState>(store) : nullptr;
        if (!ss || !ss->engine) return;
        std::optional<StoredRow> row;
        {
            std::lock_guard lock(ss->mutex);
            row = ss->engine->load_object(oid_st->pk);
        }
        if (!row) return;
        for (const auto& [k, v] : std::exchange(ms->values, {})) { static_cast<void>(k); release(v); }
        for (const auto& [attr, val] : row->attributes) {
            const auto prop = find_property(ms->entity, attr);
            const auto ps = prop ? objc.find_host_state<PropertyState>(prop) : nullptr;
            ms->values[attr] = from_store_value(val, ps ? ps->attribute_type : attr_undefined);
        }
        ms->updated = false;
        snapshot_committed(*ms);
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::lock_guard lock(cs->mutex);
        cs->updated.erase(obj);
    }, false, "v@:@B");

    method(context_cls_, "refreshAllObjects", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContextState>(s.x[0]);
        std::vector<Address> objs;
        { std::lock_guard lock(cs->mutex); objs = cs->registered; }
        for (const auto obj : objs) static_cast<void>(send2(s.x[0], "refreshObject:mergeChanges:", obj, 0));
    }, false, "v@:");

    method(context_cls_, "performBlock:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        const auto block = bridge->block_copy(s.x[2]);
        bridge->dispatch_async(bridge->main_queue(), [this, block] {
            static_cast<void>(bridge->invoke_block(block, {}));
            bridge->block_release(block);
        });
    }, false, "v@:@?");

    method(context_cls_, "performBlockAndWait:", [this](CpuState& s, GuestMemory&) {
        if (s.x[2]) static_cast<void>(bridge->invoke_block(s.x[2], {}));
    }, false, "v@:@?");

    method(context_cls_, "mergeChangesFromContextDidSaveNotification:", [this](CpuState& s, GuestMemory&) {
        const auto notif = s.x[2];
        if (!notif) return;
        const auto info = send0(notif, "userInfo");
        if (!info) return;
        const auto upd_k = cf.string("updated");
        if (const auto upd = cf.dictionary_value(info, upd_k)) {
            for (const auto other_obj : collection_items(upd)) {
                const auto oid = send0(other_obj, "objectID");
                if (const auto local = send1(s.x[0], "objectRegisteredForID:", oid)) {
                    static_cast<void>(send2(s.x[0], "refreshObject:mergeChanges:", local, 0));
                }
            }
        }
        release(upd_k);
    }, false, "v@:@");

    method(context_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto cs = objc.find_host_state<ContextState>(s.x[0])) {
            for (const auto obj : std::exchange(cs->registered, {})) {
                if (const auto ms = objc.find_host_state<ManagedObjectState>(obj)) ms->context = 0;
                release(obj);
            }
            release(std::exchange(cs->coordinator, 0));
            release(std::exchange(cs->parent_context, 0));
            release(std::exchange(cs->name, 0));
            release(std::exchange(cs->undo_manager, 0));
            release(std::exchange(cs->merge_policy, 0));
        }
        static_cast<void>(objc.send_super(s.x[0], context_cls_, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- NSPersistentContainer ----
    container_cls_ = cls(core_data, "NSPersistentContainer", "NSObject");
    method(container_cls_, "defaultDirectoryURL", [this](CpuState& s, GuestMemory&) {
        std::string dir = "/tmp";
        if (const auto fm_cls = objc.find_class("NSFileManager")) {
            const auto fm = send0(fm_cls, "defaultManager");
            const auto urls = send2(fm, "URLsForDirectory:inDomains:", 14, 1);   // NSApplicationSupportDirectory, NSUserDomainMask
            if (urls) {
                const auto items = cf.array_values(urls);
                if (!items.empty()) { s.x[0] = items.front(); return; }
            }
        }
        s.x[0] = bridge->autorelease(cf.file_url(dir, true));
    }, true);
    method(container_cls_, "initWithName:managedObjectModel:", [this](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], container_cls_, objc.selector("init")).x0;
        if (!self) { s.x[0] = 0; return; }
        auto cs = objc.host_state<ContainerState>(self);
        cs->name = text(s.x[2]);
        cs->model = s.x[3] ? retain(s.x[3]) : retain(send1(model_cls_, "mergedModelFromBundles:", 0));
        cs->coordinator = send1(objc.allocate(coordinator_cls_), "initWithManagedObjectModel:", cs->model);
        cs->view_context = send1(objc.allocate(context_cls_), "initWithConcurrencyType:", 2);
        static_cast<void>(send1(cs->view_context, "setPersistentStoreCoordinator:", cs->coordinator));
        const auto base_url = send0(container_cls_, "defaultDirectoryURL");
        std::string base_path = base_url ? cf.url_path(base_url) : "/tmp";
        if (!base_path.empty() && base_path.back() != '/') base_path.push_back('/');
        const auto store_url = cf.file_url(base_path + cs->name + ".sqlite", false);
        const auto desc = send1(objc.allocate(store_desc_cls_), "initWithURL:", store_url);
        release(store_url);
        cs->descriptions.push_back(desc);
        s.x[0] = self;
    });
    method(container_cls_, "initWithName:", [this](CpuState& s, GuestMemory&) {
        const auto model = send1(model_cls_, "mergedModelFromBundles:", 0);
        s.x[0] = send2(s.x[0], "initWithName:managedObjectModel:", s.x[2], model);
    });
    method(container_cls_, "persistentContainerWithName:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(send1(objc.allocate(container_cls_), "initWithName:", s.x[2]));
    }, true);
    method(container_cls_, "persistentContainerWithName:managedObjectModel:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(send2(objc.allocate(container_cls_), "initWithName:managedObjectModel:", s.x[2], s.x[3]));
    }, true);
    method(container_cls_, "name", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.string(objc.host_state<ContainerState>(s.x[0])->name));
    });
    method(container_cls_, "managedObjectModel", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ContainerState>(s.x[0])->model;
    });
    method(container_cls_, "persistentStoreCoordinator", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ContainerState>(s.x[0])->coordinator;
    });
    method(container_cls_, "viewContext", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.host_state<ContainerState>(s.x[0])->view_context;
    });
    method(container_cls_, "persistentStoreDescriptions", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.array(objc.host_state<ContainerState>(s.x[0])->descriptions));
    });
    method(container_cls_, "setPersistentStoreDescriptions:", [this](CpuState& s, GuestMemory&) {
        auto cs = objc.host_state<ContainerState>(s.x[0]);
        std::vector<Address> next;
        if (s.x[2]) {
            for (const auto d : cf.array_values(s.x[2])) next.push_back(retain(d));
        }
        const auto old = std::exchange(cs->descriptions, std::move(next));
        for (const auto d : old) release(d);
    }, false, "v@:@");
    method(container_cls_, "loadPersistentStoresWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContainerState>(s.x[0]);
        const auto handler = s.x[2];
        for (const auto desc : cs->descriptions) {
            static_cast<void>(send2(cs->coordinator, "addPersistentStoreWithDescription:completionHandler:", desc, handler));
        }
    }, false, "v@:@?");
    method(container_cls_, "newBackgroundContext", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.host_state<ContainerState>(s.x[0]);
        const auto bg = send1(objc.allocate(context_cls_), "initWithConcurrencyType:", 1);
        static_cast<void>(send1(bg, "setPersistentStoreCoordinator:", cs->coordinator));
        s.x[0] = bg;   // +1 (new* naming convention)
    });
    method(container_cls_, "performBackgroundTask:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        const auto bg = send0(s.x[0], "newBackgroundContext");
        const auto block = bridge->block_copy(s.x[2]);
        bridge->dispatch_async(bridge->main_queue(), [this, bg, block] {
            static_cast<void>(bridge->invoke_block(block, {bg}));
            bridge->block_release(block);
            release(bg);
        });
    }, false, "v@:@?");
    method(container_cls_, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto cs = objc.find_host_state<ContainerState>(s.x[0])) {
            for (const auto d : std::exchange(cs->descriptions, {})) release(d);
            release(std::exchange(cs->view_context, 0));
            release(std::exchange(cs->coordinator, 0));
            release(std::exchange(cs->model, 0));
        }
        static_cast<void>(objc.send_super(s.x[0], container_cls_, objc.selector("dealloc")));
    }, false, "v@:");
}

void CoreDataProvider::install() {
    ProcessContext::add_provider_library(std::string(core_data));
    install_constants();
    install_schema_classes();
    install_store_and_coordinator();
    install_managed_object_and_fetch();
    install_context_and_container();
}

} // namespace

void install_coredata(gui::InstallContext& context) { std::make_shared<CoreDataProvider>(context)->install(); }

} // namespace alchemy::coredata
