#include "alchemy/gui/fill_provider.hpp"

#include "alchemy/engine_adapter.hpp"
#include "alchemy/placeholder_exports.hpp"
#include "alchemy/registration_audit.hpp"

#include <iostream>
#include <new>

namespace alchemy::gui::fill {

Provider::Provider(InstallContext& context)
    : process(context.process), objc(context.objc), cf(context.cf), bridge(security::bridge()) {}

bool Provider::has(std::string_view library, std::string_view name) const {
    return bridge->exported(library, name);
}

void Provider::raw(std::string_view library, std::string_view name, transmute::GuestCallHandler handler,
                   const std::source_location& where) {
    registration_audit::Site site(where);
    const bool skipped = has(library, name);
    registration_audit::record_fill(library, name, skipped, where);
    if (skipped) return;
    bridge->function(library, name, [owner = shared_from_this(), handler = std::move(handler)](CpuState& s, GuestMemory& m) {
        handler(s, m);
    });
}

void Provider::failure(std::string_view library, std::string_view name, std::int32_t code,
                       std::initializer_list<unsigned> clear, const std::source_location& where) {
    std::vector<unsigned> outputs(clear);
    raw(library, name, [code, outputs](CpuState& s, GuestMemory& m) {
        for (const auto index : outputs) {
            const auto out = index < 8 ? s.x[index] : m.read64(s.sp + (index - 8) * 8ULL);
            if (out) m.write64(out, 0);
        }
        s.x[0] = status(code);
    }, where);
}

void Provider::constant(std::string_view library, std::string_view name, std::uint64_t value,
                        const std::source_location& where) {
    raw(library, name, [value](CpuState& s, GuestMemory&) { s.x[0] = value; }, where);
}

void Provider::constant_real(std::string_view library, std::string_view name, double value,
                             const std::source_location& where) {
    raw(library, name, [value](CpuState& s, GuestMemory&) { return_real(s, value); }, where);
}

void Provider::string(std::string_view library, std::string_view name, std::string_view value,
                      const std::source_location& where) {
    registration_audit::Site site(where);
    const bool skipped = has(library, name);
    registration_audit::record_fill(library, name, skipped, where);
    if (!skipped) static_cast<void>(bridge->export_string(library, name, value));
}

void Provider::value(std::string_view library, std::string_view name, std::uint64_t word,
                     const std::source_location& where) {
    registration_audit::Site site(where);
    const bool skipped = has(library, name);
    registration_audit::record_fill(library, name, skipped, where);
    if (!skipped) bridge->export_value(library, name, word);
}

Address Provider::data(std::string_view library, std::string_view name, std::span<const std::uint8_t> bytes,
                       std::uint64_t alignment, const std::source_location& where) {
    registration_audit::Site site(where);
    if (const auto found = process.resolve(library, name); found && !take_placeholder_export(process, library, name)) {
        registration_audit::record_fill(library, name, true, where);
        return found->address;
    }
    registration_audit::record_fill(library, name, false, where);
    const auto address = process.allocate_guest(bytes.empty() ? 1 : bytes.size(), alignment);
    if (!bytes.empty()) process.main_engine().write_bytes(address, bytes);
    process.install_export(std::string(library), std::string(name), {address, ExportKind::data});
    return address;
}

Address Provider::cstring(std::string_view text) {
    const auto address = process.allocate_guest(text.size() + 1, 1);
    std::vector<std::uint8_t> bytes(text.begin(), text.end());
    bytes.push_back(0);
    process.main_engine().write_bytes(address, bytes);
    return address;
}

Address Provider::cls(std::string_view library, std::string_view name, std::string_view superclass,
                      const std::source_location& where) {
    registration_audit::Site site(where);
    auto existing = objc.find_class(name);
    if (!existing) {
        const auto parent = objc.find_class(superclass);
        if (!parent) throw std::runtime_error("Alchemy: superclass " + std::string(superclass) + " of " + std::string(name) + " is missing");
        existing = objc.register_native_class(std::string(name), parent, 8);
        created_.insert(existing);
    }
    const std::string class_symbol = "_OBJC_CLASS_$_" + std::string(name);
    if (created_.contains(existing)) {
        // register_native_class publishes a new class under libobjc and
        // Foundation itself: that is this registration, not a skip.
        const ProcessContext::RuntimeLookup lookup;
        if (const auto bound = process.resolve(library, class_symbol); bound && bound->address == existing) return existing;
    }
    const bool skipped = has(library, class_symbol);
    registration_audit::record_fill(library, class_symbol, skipped, where);
    if (!skipped) {
        process.install_export(std::string(library), class_symbol, {existing, ExportKind::data});
        process.install_export(std::string(library), "_OBJC_METACLASS_$_" + std::string(name),
                               {process.main_engine().read64(existing), ExportKind::data});
    }
    return existing;
}

void Provider::method(Address target, std::string_view selector, transmute::GuestCallHandler handler,
                      bool class_method, std::string types, const std::source_location& where) {
    registration_audit::Site site(where);
    if (!created_.contains(target)) return;
    static_cast<void>(objc.add_native_method(
        target, std::string(selector),
        [owner = shared_from_this(), handler = std::move(handler)](CpuState& s, GuestMemory& m) { handler(s, m); },
        class_method, std::move(types)));
}

void Provider::unsupported(std::string_view library, std::string_view name, std::string_view why,
                           const std::source_location& where) {
    registration_audit::Site site(where);
    const bool skipped = has(library, name);
    registration_audit::record_fill(library, name, skipped, where);
    if (skipped) return;
    auto message = "Alchemy: " + std::string(name.substr(1)) + " is unsupported (" + std::string(why) + ")";
    bridge->function(library, name, [message = std::move(message)](CpuState&, GuestMemory&) {
        throw std::runtime_error(message);
    });
    mark_placeholder_export(process, library, name);
}

void Provider::notice_once(const std::string& text) {
    std::lock_guard lock(notice_mutex_);
    if (notices_.insert(text).second) std::cerr << "alchemy: " << text << std::endl;
}

Address Provider::call(std::string_view library, std::string_view name, std::initializer_list<Address> arguments) {
    return bridge->call(library, name, arguments);
}

Address Provider::symbol(std::string_view library, std::string_view name) const {
    return bridge->symbol(library, name);
}

CallResult Provider::call_regs(std::string_view library, std::string_view name, const CallRegs& registers) {
    return EngineAdapter(process.calling_engine()).call_regs(symbol(library, name), registers);
}

void Provider::register_type(Address target, TypeId id) {
    bridge->register_type_id(target, static_cast<security::TypeId>(id));
}

void Provider::set_errno(std::uint32_t value) { process.set_errno(value); }

std::string Provider::read_cstring(GuestMemory& m, Address address, std::size_t maximum) const {
    if (!address) return {};
    bool terminated{};
    const auto bytes = m.read_string(address, 1, maximum, &terminated);
    return {bytes.begin(), bytes.end()};
}

Address Provider::malloc(std::uint64_t size) {
    const auto address = call(libsystem, "_malloc", {size ? size : 1});
    if (!address) throw std::bad_alloc();
    return address;
}

void Provider::free(Address address) {
    if (address) static_cast<void>(call(libsystem, "_free", {address}));
}

Address Provider::strdup(std::string_view text) {
    const auto address = malloc(text.size() + 1);
    std::vector<std::uint8_t> bytes(text.begin(), text.end());
    bytes.push_back(0);
    memory().write_bytes(address, bytes);
    return address;
}

Address Provider::retain(Address object) { return object ? call(core_foundation, "_CFRetain", {object}) : 0; }
void Provider::release(Address object) { if (object) static_cast<void>(call(core_foundation, "_CFRelease", {object})); }

} // namespace alchemy::gui::fill
