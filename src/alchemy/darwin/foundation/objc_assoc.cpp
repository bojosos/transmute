#include "alchemy/darwin/kit/support/support_kit.hpp"

#include <map>
#include <utility>

// libobjc associated objects (objc_setAssociatedObject & co, used by Qt's
// Cocoa plugin), installed only when the Objective-C runtime provider has
// none. Values are kept in a process-wide side table keyed by (object, key)
// with the requested policy: ASSIGN stores the pointer, RETAIN retains,
// COPY sends -copy. Each guest process owns its table, and its ObjectStore
// removes entries before an object's address can be reused.
namespace alchemy::gui::support_kit {
namespace {

constexpr std::uint64_t policy_assign = 0, policy_retain_nonatomic = 1, policy_copy_nonatomic = 3,
    policy_retain = 0x301, policy_copy = 0x303, policy_system_object = 1ULL << 16;

struct Entry { Address value{}; std::uint64_t policy{}; bool system_object{}; };
struct Table {
    std::mutex mutex;
    std::map<Address, std::map<Address, Entry>> objects;
};

bool owns(std::uint64_t policy) {
    return policy == policy_retain || policy == policy_retain_nonatomic || policy == policy_copy ||
           policy == policy_copy_nonatomic;
}

void drop(Support& support, const Entry& entry) {
    if (entry.value && owns(entry.policy)) static_cast<void>(support.call(objc_library, "_objc_release", {entry.value}));
}

} // namespace

void install_objc_associations(Support& support) {
    const auto s = support.shared_from_this();
    const auto table = std::make_shared<Table>();
    const auto clear = [s, table](Address object, bool destroying) {
        std::map<Address, Entry> keys;
        {
            std::lock_guard lock(table->mutex);
            const auto found = table->objects.find(object);
            if (found == table->objects.end()) return;
            auto& current = found->second;
            if (destroying) keys.swap(current);
            else {
                // System associations survive objc_removeAssociatedObjects.
                for (auto it = current.begin(); it != current.end();) {
                    if (it->second.system_object) ++it;
                    else keys.insert(current.extract(it++));
                }
            }
            if (current.empty()) table->objects.erase(found);
        }
        // A release can tear down another owner or reenter the association APIs.
        // System objects must outlive the ordinary associations.
        for (const auto& [key, entry] : keys) if (!entry.system_object) drop(*s, entry);
        if (destroying)
            for (const auto& [key, entry] : keys) if (entry.system_object) drop(*s, entry);
    };
    if (!support.process.resolve(objc_library, "_objc_setAssociatedObject")) {
        support.process.objects().set_association_clearer([clear](Address object) { clear(object, true); });
        support.process.objects().add_image_reference_check([table](Address begin, Address end) {
            const auto inside = [=](Address address) { return address >= begin && address < end; };
            std::lock_guard lock(table->mutex);
            for (const auto& [owner, entries] : table->objects) {
                if (inside(owner)) return true;
                for (const auto& [key, entry] : entries)
                    if (inside(key) || inside(entry.value)) return true;
            }
            return false;
        });
    }
    support.fill_function(objc_library, "_objc_setAssociatedObject", [s, table](CpuState& c, GuestMemory&) {
        const auto object = c.x[0], key = c.x[1], value = c.x[2], policy = c.x[3] & ~policy_system_object;
        if (!object) return;
        static_cast<void>(s->call(objc_library, "___alchemy_objc_check_association", {object}));
        if (policy != policy_assign && !owns(policy)) fail("objc_setAssociatedObject: unknown association policy");
        Entry entry{value, policy, (c.x[3] & policy_system_object) != 0};
        if (value && (policy == policy_retain || policy == policy_retain_nonatomic))
            entry.value = s->call(objc_library, "_objc_retain", {value});
        else if (value && (policy == policy_copy || policy == policy_copy_nonatomic))
            entry.value = s->send(value, "copy").x0;
        Entry old{};
        bool first = false;
        try {
            std::lock_guard lock(table->mutex);
            if (entry.value) {
                auto [owner, inserted] = table->objects.try_emplace(object);
                first = inserted;
                if (first) {
                    try {
                        owner->second.emplace(key, entry);
                        s->process.objects().mark_associated(object);
                    } catch (...) { table->objects.erase(owner); throw; }
                } else old = std::exchange(owner->second[key], entry);
            } else if (const auto owner = table->objects.find(object); owner != table->objects.end()) {
                if (const auto found = owner->second.find(key); found != owner->second.end()) {
                    old = found->second;
                    owner->second.erase(found);
                    if (owner->second.empty()) table->objects.erase(owner);
                }
            }
        } catch (...) {
            drop(*s, entry); // release/copy cleanup can call back into the table
            throw;
        }
        if (first) {
            static_cast<void>(s->objc.send_if_responds(object, s->objc.selector("_noteAssociatedObjects")));
        }
        drop(*s, old);
    });
    support.fill_function(objc_library, "_objc_getAssociatedObject", [table](CpuState& c, GuestMemory&) {
        std::lock_guard lock(table->mutex);
        Address value{};
        if (const auto found = table->objects.find(c.x[0]); found != table->objects.end())
            if (const auto entry = found->second.find(c.x[1]); entry != found->second.end()) value = entry->second.value;
        c.x[0] = value;
    });
    support.fill_function(objc_library, "_objc_removeAssociatedObjects", [clear](CpuState& c, GuestMemory&) {
        clear(c.x[0], false);
    });
}

} // namespace alchemy::gui::support_kit
