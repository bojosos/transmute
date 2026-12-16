#include "alchemy/process_context.hpp"

#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/darwin_frameworks.hpp"
#include "alchemy/darwin_process.hpp"
#include "alchemy/darwin_version.hpp"
#include "alchemy/object_store.hpp"
#include "alchemy/path.hpp"
#include "alchemy/released_ranges.hpp"
#include "alchemy/perf.hpp"
#include "alchemy/placeholder_exports.hpp"
#include "alchemy/process_tree.hpp"
#include "alchemy/registration_audit.hpp"
#include "transmute/jit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

namespace alchemy {
namespace {

constexpr std::string_view libsystem = "/usr/lib/libSystem.B.dylib";
// The two fixed name sets on the registration and bind paths have many
// different lengths. Index the candidates at compile time. Most names
// (notably the long synthetic Objective-C method symbols) have no candidates.
template<std::size_t N>
struct RegistrationNames {
    std::array<std::string_view, N> names;
    std::array<std::uint64_t, 64> by_length{};
    consteval explicit RegistrationNames(std::array<std::string_view, N> values) : names(values) {
        static_assert(N <= 64);
        for (std::size_t i = 0; i < N; ++i) by_length.at(names[i].size()) |= 1ULL << i;
    }
    bool contains(std::string_view value) const noexcept {
        if (value.size() >= by_length.size()) return false;
        auto candidates = by_length[value.size()];
        while (candidates) {
            if (names[static_cast<std::size_t>(std::countr_zero(candidates))] == value) return true;
            candidates &= candidates - 1;
        }
        return false;
    }
};

// libSystem's component libraries, and /usr/lib/libSystem.dylib (the symbolic
// link to libSystem.B.dylib that code dlopens by its unversioned name).
constexpr RegistrationNames<11> system_aliases{{
    "/usr/lib/libSystem.dylib", "/usr/lib/system/libsystem_c.dylib", "/usr/lib/system/libsystem_m.dylib",
    "/usr/lib/system/libsystem_malloc.dylib", "/usr/lib/system/libsystem_pthread.dylib",
    "/usr/lib/system/libsystem_platform.dylib", "/usr/lib/system/libsystem_kernel.dylib",
    "/usr/lib/system/libdyld.dylib", "/usr/lib/system/libsystem_info.dylib",
    "/usr/lib/system/libsystem_blocks.dylib", "/usr/lib/system/libdispatch.dylib"}};

bool system_alias(std::string_view value) {
    return system_aliases.contains(value);
}

// Frameworks that re-export each other's API: AudioUnit.framework is a thin
// re-export of AudioToolbox, where the AudioComponent / AudioUnit /
// AudioOutputUnit functions live, so an image linked against either finds a
// name registered under the other (Chrome links AudioUnit, Electron
// AudioToolbox). Likewise AVFoundation re-exports AVFAudio, where the audio
// classes and constants (AVSpeechUtteranceDefaultSpeechRate, ...) live: Godot
// binds them through AVFoundation, newer builds through AVFAudio. One hop only.
constexpr std::string_view audio_toolbox_library = "/System/Library/Frameworks/AudioToolbox.framework/Versions/A/AudioToolbox";
constexpr std::string_view audio_unit_library = "/System/Library/Frameworks/AudioUnit.framework/Versions/A/AudioUnit";
constexpr std::string_view av_foundation_library = "/System/Library/Frameworks/AVFoundation.framework/Versions/A/AVFoundation";
constexpr std::string_view avf_audio_library = "/System/Library/Frameworks/AVFAudio.framework/Versions/A/AVFAudio";
std::string_view reexport_partner(std::string_view library) {
    if (library == audio_toolbox_library) return audio_unit_library;
    if (library == audio_unit_library) return audio_toolbox_library;
    if (library == av_foundation_library) return avf_audio_library;
    if (library == avf_audio_library) return av_foundation_library;
    return {};
}

// Invalidates every thread's ProcessContext::thread cache: bumped when a
// thread context is released and when a process context is created or
// destroyed (a later one may reuse its address).
std::atomic<std::uint64_t> thread_generation{1};

// ProcessContext::exports_ key.
std::string export_key(std::string_view library, std::string_view symbol) {
    std::string key;
    key.reserve(library.size() + symbol.size() + 1);
    key.append(library).append(1, '\x1f').append(symbol);
    return key;
}

// A provider has no guest object file. Its header describes just this read-only
// page, with the virtual platform's minimum and no claimed build SDK or UUID.
ProviderImageInfo write_provider_header(transmute::ReferenceEngine& memory, std::uint64_t header,
                                        std::string_view library) {
    constexpr auto segment = 32U, build = segment + 72U, id = build + 24U;
    const auto id_size = (24U + static_cast<std::uint32_t>(library.size()) + 1U + 7U) & ~7U;
    memory.fill_bytes(header, 0, ProviderImageInfo::size);
    memory.write32(header, 0xfeedfacf);       // mach_header_64
    memory.write32(header + 4, 0x0100000c);   // CPU_TYPE_ARM64
    memory.write32(header + 12, 6);           // MH_DYLIB
    memory.write32(header + 16, 3);
    memory.write32(header + 20, id + id_size - segment);
    memory.write32(header + segment, 0x19);   // LC_SEGMENT_64
    memory.write32(header + segment + 4, 72);
    constexpr std::array<std::uint8_t, 6> text{'_', '_', 'T', 'E', 'X', 'T'};
    memory.write_bytes(header + segment + 8, text);
    memory.write64(header + segment + 24, header);
    memory.write64(header + segment + 32, ProviderImageInfo::size);
    memory.write64(header + segment + 48, id + id_size);
    memory.write32(header + segment + 56, 1); // VM_PROT_READ
    memory.write32(header + segment + 60, 1);
    memory.write32(header + build, 0x32);     // LC_BUILD_VERSION
    memory.write32(header + build + 4, 24);
    memory.write32(header + build + 8, 1);    // PLATFORM_MACOS
    memory.write32(header + build + 12, macos_packed_version);
    memory.write32(header + id, 0xd);         // LC_ID_DYLIB
    memory.write32(header + id + 4, id_size);
    memory.write32(header + id + 8, 24);
    const auto path = header + id + 24;
    memory.write_bytes(path, {reinterpret_cast<const std::uint8_t*>(library.data()), library.size()});
    memory.set_memory_access(header, true, false, false);
    return {header, path, {}};
}

} // namespace

ProcessContext::ProcessContext(transmute::ReferenceEngine& engine, OutputWriter writer)
    : engine_(engine), writer_(std::move(writer)) {
    if (!writer_) throw std::invalid_argument("Alchemy process requires an output backend");
    objects_ = std::make_unique<ObjectStore>(*this);
    thread_generation.fetch_add(1, std::memory_order_acq_rel);
}

ProcessContext::~ProcessContext() {
    std::vector<std::function<void()>> hooks;
    { std::lock_guard lock(mutex_); hooks.swap(teardown_); }
    for (auto hook = hooks.rbegin(); hook != hooks.rend(); ++hook) {
        try { (*hook)(); } catch (...) { }
    }
    thread_generation.fetch_add(1, std::memory_order_acq_rel);
    // Worker owners must quiesce before their service state or this context dies.
    objects_.reset();
    for (const auto address : callbacks_) engine_.unregister_guest_call(address);
    for (const auto& [address, size] : allocations_) {
        static_cast<void>(size);
        try { engine_.unmap_memory(address); } catch (...) { }
    }
}

transmute::ReferenceEngine& ProcessContext::calling_engine() const {
    auto* active = transmute::ReferenceEngine::current();
    return active ? *active : engine_;
}

ThreadContext::PriorityScope::PriorityScope(ThreadContext& owner) noexcept
    : owner_(owner), outer_(owner.priority_scope) {
    owner.priority_scope = this;
}

ThreadContext::PriorityScope::~PriorityScope() { owner_.priority_scope = outer_; }

void ThreadContext::PriorityScope::donate(std::int32_t priority) noexcept {
    auto old = floor_.load(std::memory_order_relaxed);
    while (old < priority && !floor_.compare_exchange_weak(old, priority, std::memory_order_relaxed)) {}
}

std::int32_t ThreadContext::effective_priority() const noexcept {
    // Darwin places relative priorities -15..0 within each QoS band.
    // Requested pthread attributes survive a temporary dispatch override.
    const auto qos = dispatch_qos ? dispatch_qos : requested_qos;
    const auto relative = std::clamp(dispatch_qos ? dispatch_relative : requested_relative, -15, 0);
    const auto band = [relative](int low, int high) { return high + (high - low) * relative / 16; };
    std::int32_t priority;
    switch (qos) {
    case 0x21: priority = band(37, 46); break; // user interactive
    case 0x19: priority = band(31, 37); break; // user initiated
    case 0x11: priority = band(4, 20); break;  // utility
    case 0x09: priority = band(0, 4); break;   // background
    default: priority = band(20, 31); break;
    }
    for (auto scope = priority_scope; scope; scope = scope->outer_)
        priority = std::max(priority, scope->floor_.load(std::memory_order_relaxed));
    return priority;
}

std::uint64_t ThreadContext::darwin_id(std::uint64_t local_id) noexcept {
    // A snapshot child inherits its caller's pthread_t and local identity,
    // but gets a fresh ID even before its first guest instruction.
    return (static_cast<std::uint64_t>(host::process::current_pid()) << 32) | local_id;
}

std::shared_ptr<ThreadContext> ProcessContext::thread(transmute::ReferenceEngine& engine) {
    // Per-thread cache of the last answer (__tlv_bootstrap, errno and every
    // libSystem call ask, thousands of times per frame): valid while no
    // thread context was released since (generation).
    struct Cache {
        const ProcessContext* owner{};
        const transmute::ReferenceEngine* engine{};
        std::uint64_t generation{};
        std::shared_ptr<ThreadContext> value;
    };
    thread_local Cache cache;
    const auto generation = thread_generation.load(std::memory_order_acquire);
    if (cache.owner == this && cache.engine == &engine && cache.generation == generation && cache.value) return cache.value;
    {
        std::lock_guard lock(mutex_);
        const auto found = threads_.find(&engine);
        if (found != threads_.end()) {
            // A context made for another thread (pthread_create) learns its host thread here.
            if (!found->second->host_thread && &engine == &calling_engine())
                found->second->host_thread = host::process::current_thread_id();
            cache = {this, &engine, generation, found->second};
            return found->second;
        }
    }
    const auto errno_address = allocate_guest(8);
    auto result = std::make_shared<ThreadContext>();
    result->engine = &engine;
    result->errno_address = errno_address;
    if (&engine == &calling_engine()) result->host_thread = host::process::current_thread_id();
    bool inserted = false;
    {
        std::lock_guard lock(mutex_);
        auto [position, fresh] = threads_.try_emplace(&engine, result);
        inserted = fresh;
        if (fresh) {
            result->identity = next_thread_++;
            ++threads_seen_;
        }
        else result = position->second;
    }
    if (!inserted) release_guest(errno_address);
    return result;
}

std::shared_ptr<ThreadContext> ProcessContext::current_thread() { return thread(calling_engine()); }

void ProcessContext::at_teardown(std::function<void()> hook) {
    std::lock_guard lock(mutex_);
    teardown_.push_back(std::move(hook));
}

void ProcessContext::at_hang_dump(std::function<std::string()> section) {
    std::lock_guard lock(mutex_);
    hang_dump_sections_.push_back(std::move(section));
}

std::string ProcessContext::hang_dump_sections() const {
    std::vector<std::function<std::string()>> sections;
    {
        std::lock_guard lock(mutex_);
        sections = hang_dump_sections_;
    }
    std::string out;
    for (const auto& section : sections) {
        try { out += section(); } catch (...) {}
    }
    return out;
}

std::uint64_t ProcessContext::threads_seen() const {
    std::lock_guard lock(mutex_);
    return threads_seen_;
}

std::vector<std::uint64_t> ProcessContext::thread_identities() const {
    std::lock_guard lock(mutex_);
    std::vector<std::uint64_t> identities;
    identities.reserve(threads_.size());
    for (const auto& [engine, thread] : threads_) { static_cast<void>(engine); identities.push_back(thread->identity); }
    std::sort(identities.begin(), identities.end());
    return identities;
}

std::vector<ProcessContext::ThreadSnapshot> ProcessContext::thread_snapshots() const {
    std::lock_guard lock(mutex_);
    std::vector<ThreadSnapshot> snapshots;
    snapshots.reserve(threads_.size());
    for (const auto& [engine, thread] : threads_) snapshots.push_back({thread->identity, thread->host_thread, engine->state()});
    return snapshots;
}

std::string ProcessContext::export_name(std::uint64_t address) const {
    std::lock_guard lock(mutex_);
    for (const auto& [key, value] : exports_) {
        if (value.address != address || value.kind != ExportKind::function) continue;
        const auto split = key.find('\x1f');
        return split == std::string::npos ? key : key.substr(split + 1) + " (" + key.substr(0, split) + ")";
    }
    return {};
}

const ProcessContext::ProviderExports& ProcessContext::provider_exports_locked() {
    if (provider_exports_) return *provider_exports_;
    ProviderExports index;
    index.addresses.reserve(exports_.size());
    const auto rank = [](const ProviderExports::Name& name) {
        return std::tuple{name.library, name.symbol.size(), name.symbol};
    };
    for (const auto& [key, value] : exports_) {
        // Internal host callbacks have no Darwin install name.
        if (!value.address || !key.starts_with('/')) continue;
        const auto split = key.find('\x1f');
        if (split == std::string::npos || split + 1 == key.size()) continue;
        const std::string_view full(key);
        const auto library = full.substr(0, split);
        const ProviderExports::Name name{system_alias(library) ? libsystem : library, full.substr(split + 1)};
        index.libraries.insert(name.library);
        const auto [it, inserted] = index.addresses.emplace(value.address, name);
        // True aliases share storage. Never let iteration order choose the name.
        if (!inserted && rank(name) < rank(it->second)) mapped(it) = name;
    }
    // Category-only frameworks own an IMP but export no classes or functions.
    // Use add_native's hidden key for the actual NSBundle method, leaving the
    // class with Foundation and the public symbol table untouched.
    const auto bundle = exports_.find(export_key(foundation_library, "_OBJC_CLASS_$_NSBundle"));
    if (bundle != exports_.end()) {
        const auto key = "___alchemy_objc_method_" + std::to_string(bundle->second.address) + "_loadAppleScriptObjectiveCScripts";
        const auto imp = exports_.find(export_key(objc_library, key));
        if (imp != exports_.end() && imp->second.address) {
            index.libraries.insert(applescript_objc_library);
            index.addresses.insert_or_assign(imp->second.address,
                ProviderExports::Name{applescript_objc_library, "-[NSBundle loadAppleScriptObjectiveCScripts]"});
        }
    }
    return provider_exports_.emplace(std::move(index));
}

std::optional<ProviderImageInfo> ProcessContext::provider_image_locked(std::string_view library,
                                                                     std::uint64_t inherited) {
    if (library.empty() || library.size() > 4096 || library.find('\0') != std::string_view::npos) return {};
    constexpr auto size = ProviderImageInfo::size;
    if (inherited) {
        if ((inherited & (size - 1)) || inherited > UINT64_MAX - size) return {};
        // A sparse file image still owns its full declared address interval.
        for (const auto& image : images_)
            if (inherited < image.end && image.begin < inherited + size) return {};
    }
    if (const auto it = provider_images_.find(library); it != provider_images_.end()) {
        if (inherited) {
            const auto mapping = engine_.query_region(inherited);
            if (it->second.header != inherited || !mapping || mapping->base != inherited ||
                mapping->size != size || !mapping->readable || mapping->writable || mapping->executable) return {};
        }
        return it->second;
    }
    if (!provider_exports_locked().libraries.contains(library)) return {};
    if (inherited) reserve_fork_guest(inherited, size);
    const auto header = inherited ? inherited : allocate_guest_locked(size, size);
    try {
        auto image = write_provider_header(engine_, header, library);
        provider_images_.emplace(library, image);
        return image;
    } catch (...) {
        engine_.unmap_memory(header);
        allocations_.erase(header);
        throw;
    }
}

std::optional<ProviderImageInfo> ProcessContext::provider_image(std::string_view library) {
    std::lock_guard lock(mutex_);
    return provider_image_locked(system_alias(library) ? libsystem : library);
}

const ProviderImageInfo* ProcessContext::metadata_at_locked(std::uint64_t address) const {
    const auto page = address & ~(ProviderImageInfo::size - 1);
    for (const auto& entry : provider_images_) if (entry.second.header == page) return &entry.second;
    return nullptr;
}

std::uint64_t ProcessContext::provider_header_at(std::uint64_t address) const {
    std::lock_guard lock(mutex_);
    const auto* metadata = metadata_at_locked(address);
    return metadata ? metadata->header : 0;
}

std::optional<ProviderImageInfo> ProcessContext::provider_image_at(std::uint64_t address) {
    if (!address) return {};
    std::lock_guard lock(mutex_);
    if (const auto* metadata = metadata_at_locked(address)) return *metadata;
    const auto& exports = provider_exports_locked().addresses;
    const auto it = exports.find(address);
    if (it == exports.end()) return {};
    auto image = provider_image_locked(it->second.library);
    if (image) image->symbol = it->second.symbol;
    return image;
}

void ProcessContext::release_thread(transmute::ReferenceEngine& engine) {
    std::shared_ptr<ThreadContext> retired;
    {
        std::lock_guard lock(mutex_);
        const auto found = threads_.find(&engine);
        if (found == threads_.end()) return;
        retired = std::move(found->second);
        threads_.erase(found);
        thread_generation.fetch_add(1, std::memory_order_acq_rel);
    }
    if (retired->dlerror_address) release_guest(retired->dlerror_address);
    release_guest(retired->errno_address);
}

std::uint64_t ProcessContext::allocate_guest(std::uint64_t size, std::uint64_t alignment) {
    if (alignment == 0 || !std::has_single_bit(alignment) || alignment > (1ULL << 30)) {
        throw std::invalid_argument("invalid guest allocation alignment");
    }
    size = std::max<std::uint64_t>(size, 1);
    if (size > std::numeric_limits<std::size_t>::max() || size > (1ULL << 32)) {
        throw std::bad_alloc();
    }
    std::lock_guard lock(mutex_);
    return allocate_guest_locked(size, alignment);
}

// The child is still single-threaded and has not resumed guest execution.
void ProcessContext::reserve_fork_guest(std::uint64_t address, std::size_t size) {
    if (!address || !size || size > UINT64_MAX - address)
        throw std::runtime_error("invalid private allocation in fork child");
    if (!engine_.is_range_available(address, size)) {
        if (engine_fork_host_conflict(engine_, address, size)) throw ForkImageConflict{};
        std::ostringstream message;
        message << "fork child cannot reserve a private allocation at 0x" << std::hex << address
                << " size 0x" << size;
        if (const auto info = engine_.query_region(address))
            message << " (overlaps 0x" << info->base << " size 0x" << info->size << ")";
        throw std::runtime_error(message.str());
    }
    engine_.map_memory(address, size);
    try {
        if (!allocations_.emplace(address, size).second)
            throw std::runtime_error("conflicting private allocation in fork child");
    } catch (...) { engine_.unmap_memory(address); throw; }
}

std::uint64_t ProcessContext::allocate_guest_locked(std::uint64_t size, std::uint64_t alignment) {
    const auto mask = alignment - 1;
    if (next_address_ > UINT64_MAX - mask) throw std::bad_alloc();
    auto address = (next_address_ + mask) & ~mask;
    for (unsigned attempt = 0;; ++attempt) {
        for (;;) {
            if (address > UINT64_MAX - size - 0x4000 - mask) throw std::bad_alloc();
            if (engine_.is_range_available(address, size)) break;
            address = (address + size + 0x4000 + mask) & ~mask;
        }
        // Another host thread (a driver, the thread pool) may take the range
        // between the check and the mapping: try the next one.
        try {
            engine_.map_memory(address, static_cast<std::size_t>(size));
            break;
        } catch (const std::exception&) {
            if (attempt >= 8 || engine_.is_range_available(address, size)) throw;
            address = (address + size + 0x4000 + mask) & ~mask;
        }
    }
    try { allocations_.emplace(address, size); }
    catch (...) { engine_.unmap_memory(address); throw; }
    next_address_ = address + size + 0x4000;
    return address;
}

void ProcessContext::release_guest(std::uint64_t address) {
    if (address == 0) return;
    std::lock_guard lock(mutex_);
    const auto found = allocations_.find(address);
    if (found == allocations_.end()) throw std::runtime_error("invalid Alchemy guest allocation");
    engine_.unmap_memory(address);
    {
        // The releasing call, for a later fault on this range (released_ranges.hpp).
        std::uint64_t pc = 0, lr = 0;
        try { const auto& state = calling_engine().state(); pc = state.pc; lr = state.x[30]; } catch (...) {}
        released_ranges::record(address, found->second, pc, lr);
    }
    allocations_.erase(found);
}

void ProcessContext::set_errno(std::uint32_t value) {
    const auto current = current_thread();
    calling_engine().write32(current->errno_address, value);
}

void ProcessContext::set_dlerror(std::string message) { current_thread()->dlerror = std::move(message); }

OutputResult ProcessContext::output(unsigned descriptor, std::span<const std::uint8_t> bytes) const {
    if (descriptor_output) return descriptor_output(descriptor, bytes);
    return host_output(descriptor, bytes);
}

OutputResult ProcessContext::host_output(unsigned descriptor, std::span<const std::uint8_t> bytes) const {
    // ALCHEMY_PERF: a guest line "ALCHEMY_PERF_PHASE <name>" records a
    // startup phase (scripts/perf/startup_probe.py marks Python and UI milestones).
    if (perf::enabled()) {
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        constexpr std::string_view marker = "ALCHEMY_PERF_PHASE ";
        for (auto at = text.find(marker); at != std::string_view::npos; at = text.find(marker, at + 1)) {
            const auto begin = at + marker.size();
            const auto end = std::min({text.find('\n', begin), text.find(" @", begin), text.size()});
            perf::phase("guest: " + std::string(text.substr(begin, end - begin)));
        }
    }
    std::lock_guard lock(output_mutex_);
    const auto result = writer_(descriptor, bytes);
    if (result.bytes_written > bytes.size()) {
        throw std::runtime_error("Alchemy output backend returned an invalid byte count");
    }
    return result;
}

namespace {
// ALCHEMY_TRACE_CALLS=<comma-separated symbol prefixes, or *; -prefix excludes>: diagnostic log
// of provider calls (process id and thread hash, symbol, x0..x3 on entry, x0 on return)
// to stderr (ALCHEMY_TRACE_CALLS_ERRORS=1: only the calls that return non-zero;
// ALCHEMY_TRACE_CALLS_AFTER_EXIT=1: only the calls made once the process exit is requested,
// with the guest thread number, what other threads still do while the process ends;
// ALCHEMY_TRACE_CALLS_RING=<n>: none, but each thread keeps its last n calls and the calls in
// progress, printed for the thread whose fatal signal ends the process: what led to a CHECK or
// a fault, and which providers the faulting guest callback runs inside).
// ALCHEMY_TRACE_CALLS_FILTER=<text> limits it to the Alchemy
// processes whose host command line contains <text> (for example
// "--alchemy-child-spec": guest children only).
const std::vector<std::string>& traced_call_prefixes() {
    static const std::vector<std::string> prefixes = [] {
        std::vector<std::string> values;
        std::string text, filter;
#ifdef _WIN32
        char* buffer{}; std::size_t length{};
        if (_dupenv_s(&buffer, &length, "ALCHEMY_TRACE_CALLS") == 0 && buffer) { text = buffer; std::free(buffer); }
        buffer = nullptr;
        if (_dupenv_s(&buffer, &length, "ALCHEMY_TRACE_CALLS_FILTER") == 0 && buffer) { filter = buffer; std::free(buffer); }
#else
        if (const char* value = std::getenv("ALCHEMY_TRACE_CALLS")) text = value;
        if (const char* value = std::getenv("ALCHEMY_TRACE_CALLS_FILTER")) filter = value;
#endif
        if (!filter.empty()) {
            std::string line;
#ifdef _WIN32
            for (int index = 0; index < __argc; ++index) {
                if (__argv) line += std::string(__argv[index]) + ' ';
                else if (__wargv) { for (const wchar_t* c = __wargv[index]; *c; ++c) line += static_cast<char>(*c < 0x80 ? *c : '?'); line += ' '; }
            }
#endif
            if (line.find(filter) == std::string::npos) return values;
        }
        std::size_t begin = 0;
        while (begin <= text.size() && !text.empty()) {
            const auto comma = text.find(',', begin);
            auto item = text.substr(begin, comma == std::string::npos ? std::string::npos : comma - begin);
            // "-name" excludes a prefix (kept with its '-' marker).
            const bool exclude = !item.empty() && item.front() == '-';
            if (exclude) item.erase(0, 1);
            if (!item.empty()) values.push_back((exclude ? "-" : "") + (item == "*" ? std::string() : (item.front() == '_' ? item : "_" + item)));
            if (comma == std::string::npos) break;
            begin = comma + 1;
        }
        return values;
    }();
    return prefixes;
}
// Diagnostic: ALCHEMY_DEBUG_CALL_DELAY=<microseconds>[,<text>] spends that long (busy, like slow code) in every
// provider call of the processes whose host command line contains <text>, or with "!<text>", does not contain
// it ("!--alchemy-child-spec": the root process only). A slow (cold, CPU-starved) process on demand.
std::uint64_t call_delay_microseconds() {
    static const std::uint64_t delay = [] {
        const auto value = host::process::environment("ALCHEMY_DEBUG_CALL_DELAY");
        if (!value || value->empty()) return std::uint64_t{0};
        const auto comma = value->find(',');
        auto filter = comma == std::string::npos ? std::string() : value->substr(comma + 1);
        const bool negate = !filter.empty() && filter.front() == '!';
        if (negate) filter.erase(0, 1);
        if (!filter.empty()) {
            std::string line;
#ifdef _WIN32
            for (int index = 0; index < __argc; ++index) {
                if (__argv) line += std::string(__argv[index]) + ' ';
                else if (__wargv) { for (const wchar_t* c = __wargv[index]; *c; ++c) line += static_cast<char>(*c < 0x80 ? *c : '?'); line += ' '; }
            }
#endif
            if ((line.find(filter) != std::string::npos) == negate) return std::uint64_t{0};
        }
        return static_cast<std::uint64_t>(std::strtoull(value->c_str(), nullptr, 10));
    }();
    return delay;
}
thread_local ForkChildGuard* current_fork_child_guard = nullptr;
thread_local const ProcessContext* active_child_provider = nullptr;
} // namespace

ForkChildGuard*& ProcessContext::fork_child_guard() noexcept { return current_fork_child_guard; }

namespace {
bool traced_call(std::string_view symbol) {
    const auto& prefixes = traced_call_prefixes();
    return !prefixes.empty() &&
        std::any_of(prefixes.begin(), prefixes.end(),
            [&](const std::string& prefix) { return prefix.empty() || (prefix.front() != '-' && symbol.starts_with(prefix)); }) &&
        std::none_of(prefixes.begin(), prefixes.end(),
            [&](const std::string& prefix) { return prefix.size() > 1 && prefix.front() == '-' && symbol.starts_with(prefix.substr(1)); });
}
} // namespace

void ProcessContext::set_call_leaf(std::uint64_t address, std::string_view symbol, CallLeaf leaf, void* data) {
    if (!traced_call(symbol)) mark_engine_call_custom_leaf(engine_, address, leaf, data);
}

bool ProcessContext::fast_path_allowed(std::string_view symbol) const {
    return !traced_call(symbol) && !perf::enabled();
}

bool ProcessContext::poll_parent_signals() {
    return child_launch && process_tree::child_checkpoint() && deliver_parent_signals && deliver_parent_signals();
}

std::uint64_t ProcessContext::install_function(std::string symbol,
    transmute::GuestCallHandler handler, std::string library, const std::source_location& where) {
    if (registration_audit::enabled()) {
        const bool alias = system_alias(library);
        registration_audit::record_export(alias ? libsystem : std::string_view(library), symbol, where, alias);
    }
    const bool traced = traced_call(symbol);
    if (traced) {
        handler = [this, inner = std::move(handler), name = symbol](transmute::CpuState& state, transmute::GuestMemory& memory) {
            static const bool after_exit = [] { const auto value = host::process::environment("ALCHEMY_TRACE_CALLS_AFTER_EXIT"); return value && value->starts_with("1"); }();
            if (after_exit && !exiting_.load(std::memory_order_acquire)) { inner(state, memory); return; }
            // ALCHEMY_TRACE_CALLS_RING=<n>: nothing printed; each thread keeps its last n calls (print_call_ring).
            static const std::size_t ring = [] {
                const auto value = host::process::environment("ALCHEMY_TRACE_CALLS_RING");
                return value ? static_cast<std::size_t>(std::strtoull(value->c_str(), nullptr, 10)) : std::size_t{0};
            }();
            if (ring) {
                const auto current = current_thread();
                if (!current) { inner(state, memory); return; }
                if (current->call_ring.size() != ring) current->call_ring.resize(ring);
                const auto index = current->call_ring_next++;
                char entry[192];
                std::snprintf(entry, sizeof(entry), "%s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", name.c_str(),
                    static_cast<unsigned long long>(state.x[0]), static_cast<unsigned long long>(state.x[1]),
                    static_cast<unsigned long long>(state.x[2]), static_cast<unsigned long long>(state.x[3]));
                current->call_ring[index % ring] = entry;
                current->call_stack.emplace_back(entry);
                struct Pop { std::vector<std::string>& stack; ~Pop() { stack.pop_back(); } } pop{current->call_stack};
                inner(state, memory);
                // The result, unless calls made inside this one (guest callbacks) went round the ring.
                if (current->call_ring_next - index <= ring) {
                    std::snprintf(entry, sizeof(entry), " -> 0x%llx", static_cast<unsigned long long>(state.x[0]));
                    current->call_ring[index % ring] += entry;
                }
                return;
            }
            char line[256];
            const auto process = static_cast<unsigned long long>(host::process::current_pid());
            auto thread = (process << 16) | (std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xffff);
            if (after_exit) {   // pid, then the guest thread number of the fault messages
                const auto current = current_thread();
                thread = (process << 16) | (current ? current->identity & 0xffff : 0);
            }
            std::snprintf(line, sizeof(line), "[call %llx] %s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", thread, name.c_str(),
                static_cast<unsigned long long>(state.x[0]), static_cast<unsigned long long>(state.x[1]),
                static_cast<unsigned long long>(state.x[2]), static_cast<unsigned long long>(state.x[3]));
            std::string text = line;
            // A readable C string first argument is shown (paths, formats).
            try {
                bool terminated{};
                const auto bytes = memory.read_string(state.x[0], 1, 160, &terminated);
                if (terminated && !bytes.empty() && std::all_of(bytes.begin(), bytes.end(), [](auto c) { return c >= 0x20 && c < 0x7f; }))
                    text += " \"" + std::string(bytes.begin(), bytes.end()) + "\"";
            } catch (...) {}
            // ALCHEMY_TRACE_CALLS_ERRORS=1: only the calls that return non-zero (both lines then).
            static const bool errors_only = [] { const auto value = host::process::environment("ALCHEMY_TRACE_CALLS_ERRORS"); return value && value->starts_with("1"); }();
            if (!errors_only) std::fprintf(stderr, "%s\n", text.c_str());
            inner(state, memory);
            if (errors_only) {
                if (static_cast<std::uint32_t>(state.x[0]) == 0) return;
                std::fprintf(stderr, "%s\n", text.c_str());
            }
            // A failure result (-1 as int or pointer) shows the guest errno.
            if (static_cast<std::uint32_t>(state.x[0]) == UINT32_MAX) {
                std::uint32_t error{};
                try { if (const auto current = current_thread()) error = memory.read32(current->errno_address); } catch (...) {}
                std::fprintf(stderr, "[call %llx] %s -> 0x%llx (errno %u)\n", thread, name.c_str(), static_cast<unsigned long long>(state.x[0]), error);
                return;
            }
            std::fprintf(stderr, "[call %llx] %s -> 0x%llx\n", thread, name.c_str(), static_cast<unsigned long long>(state.x[0]));
        };
    }
    if (const auto delay = call_delay_microseconds()) {   // ALCHEMY_DEBUG_CALL_DELAY
        handler = [inner = std::move(handler), delay](transmute::CpuState& state, transmute::GuestMemory& memory) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(delay);
            while (std::chrono::steady_clock::now() < until) {}
            inner(state, memory);
        };
    }
    // Installing over a placeholder (an explicit-failure stub) makes this the
    // real export: later gap-filling providers must not replace it.
    static_cast<void>(take_placeholder_export(*this, library, symbol));
    // The guard owns the original strings. Use the export key for registration
    // until it moves into the table, avoiding two extra copies per callback.
    auto key = export_key(library, symbol);
    const auto registered_library = std::string_view(key).substr(0, library.size());
    const auto registered_symbol = std::string_view(key).substr(library.size() + 1);
    auto guarded = [symbol = std::move(symbol), library = std::move(library), inner = std::move(handler),
                    child = child_launch ? this : nullptr]
                   (transmute::CpuState& state, transmute::GuestMemory& memory) {
        if (auto* guard = current_fork_child_guard) guard->check_call(library, symbol);
        else if (child && active_child_provider != child) {
            // A nested guest callback may still have the outer provider's
            // host locks on its stack. Defer asynchronous work until a safe
            // boundary or an explicit checkpoint in an unlocked wait.
            struct Restore {
                const ProcessContext* previous;
                ~Restore() { active_child_provider = previous; }
            } restore{std::exchange(active_child_provider, child)};
            child->poll_parent_signals();
            inner(state, memory);
            return;
        }
        inner(state, memory);
    };
    const auto address = engine_.register_guest_call(std::move(guarded));
    perf::name_address(address, registered_symbol);
    // The hottest libSystem/libobjc calls (thousands per frame) touch no
    // SIMD/FP register: their entries copy only the integer state. A callee
    // that runs guest code (objc_release -> dealloc) is fine: the vector
    // registers it leaves behind are caller-saved or restored by the callee.
    static constexpr RegistrationNames<46> integer_only{{
        "___tlv_bootstrap", "__tlv_bootstrap", "__alchemy_tlv_bootstrap_slow_path",
        "__alchemy_pthread_self_slow", "__alchemy_pthread_getspecific_slow",
        "__alchemy_os_unfair_lock_lock_slow", "__alchemy_os_unfair_lock_trylock_slow", "__alchemy_os_unfair_lock_unlock_slow",
        "_sched_yield",
        "_malloc", "_calloc", "_free", "_realloc", "_posix_memalign", "_malloc_size",
        "_memcpy", "_memmove", "_memset", "_bzero", "_memcmp", "_memchr", "_strlen", "_strcmp", "_strncmp", "_strchr",
        "_strcpy", "_pthread_self", "_pthread_equal", "_pthread_mutex_lock", "_pthread_mutex_unlock",
        "_pthread_mutex_trylock", "_pthread_getspecific", "_pthread_setspecific", "___error", "_objc_retain",
        "_objc_release", "_objc_autoreleasePoolPush",
        "_objc_initWeak", "_objc_storeWeak", "_objc_initWeakOrNil", "_objc_storeWeakOrNil",
        "_objc_loadWeakRetained", "_objc_loadWeak", "_objc_destroyWeak", "_objc_copyWeak", "_objc_moveWeak"}};
    // (__tlv_bootstrap's slow path is libSystem's under an internal name.)
    if (registered_library == libsystem || registered_library == "/usr/lib/libobjc.A.dylib" || registered_library == "alchemy.internal")
        if (integer_only.contains(registered_symbol))
            mark_engine_call_integer_only(engine_, address);
    // libSystem's pure memory/string functions may skip their handler (and the
    // fork-child check, which allows them) while no byte faults; a traced call
    // keeps its trace.
    if (registered_library == libsystem && !traced) mark_engine_call_leaf(engine_, address, registered_symbol);
    try {
        std::lock_guard lock(mutex_);
        callbacks_.push_back(address);
        provider_exports_.reset();
        exports_.insert_or_assign(std::move(key), RuntimeExport{address});
    } catch (...) {
        engine_.unregister_guest_call(address);
        throw;
    }
    return address;
}

void ProcessContext::install_export(std::string library, std::string symbol, RuntimeExport value,
    const std::source_location& where) {
    if (registration_audit::enabled()) {
        const bool alias = system_alias(library);
        registration_audit::record_export(alias ? libsystem : std::string_view(library), symbol, where, alias, value.address);
    }
    static_cast<void>(take_placeholder_export(*this, library, symbol));
    std::lock_guard lock(mutex_);
    provider_exports_.reset();
    exports_.insert_or_assign(export_key(library, symbol), value);
}

std::optional<RuntimeExport> ProcessContext::resolve(std::string_view library,
                                                   std::string_view symbol) const {
    const auto overridden = provider_override(library);
    const std::string_view effective = overridden.empty() ? library : std::string_view(overridden);
    const auto selected = system_alias(effective) ? libsystem : effective;
    const auto partner = reexport_partner(selected);
    {
        std::lock_guard lock(mutex_);
        thread_local std::string key;
        key.assign(selected).append(1, '\x1f').append(symbol);
        if (const auto found = exports_.find(key); found != exports_.end()) return found->second;
        if (!partner.empty()) {
            key.assign(partner).append(1, '\x1f').append(symbol);
            if (const auto found = exports_.find(key); found != exports_.end()) return found->second;
        }
    }
    if (base_resolver) {
        if (const auto address = base_resolver(selected, symbol)) return RuntimeExport{*address};
        if (!partner.empty())
            if (const auto address = base_resolver(partner, symbol)) return RuntimeExport{*address};
    }
    return std::nullopt;
}

namespace {
thread_local bool runtime_lookup_active = false;
} // namespace
ProcessContext::RuntimeLookup::RuntimeLookup() noexcept : previous(runtime_lookup_active) { runtime_lookup_active = true; }
ProcessContext::RuntimeLookup::~RuntimeLookup() { runtime_lookup_active = previous; }
bool ProcessContext::in_runtime_lookup() noexcept { return runtime_lookup_active; }

ProcessContext::ProbeMode ProcessContext::probe_mode() {
    static const ProbeMode mode = [] {
        std::string value;
#ifdef _MSC_VER
        char* buffer = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&buffer, &length, "ALCHEMY_PROBE_MISSING") == 0 && buffer) {
            value = buffer;
            std::free(buffer);
        }
#else
        if (const char* buffer = std::getenv("ALCHEMY_PROBE_MISSING")) value = buffer;
#endif
        if (value == "trap") return ProbeMode::trap;
        if (value == "zero") return ProbeMode::zero;
        return ProbeMode::off;
    }();
    return mode;
}

namespace {
std::mutex& added_provider_mutex() { static std::mutex value; return value; }
std::set<std::string, std::less<>>& added_provider_libraries() { static std::set<std::string, std::less<>> value; return value; }
struct ProviderOverrideRule {
    ProcessContext::ProviderOverrideMatcher matcher;
    std::string canonical;
};
using ProviderRules = std::vector<ProviderOverrideRule>;
// Updates are rare. Readers keep the current rules alive while invoking
// matchers outside the registry lock (a matcher may itself register a rule).
std::shared_ptr<const ProviderRules>& provider_override_rules() {
    static std::shared_ptr<const ProviderRules> value;
    return value;
}
} // namespace

void ProcessContext::add_provider_library(std::string library) {
    std::lock_guard lock(added_provider_mutex());
    added_provider_libraries().insert(std::move(library));
}

void ProcessContext::add_provider_override(ProviderOverrideMatcher matcher, std::string canonical_library) {
    std::lock_guard lock(added_provider_mutex());
    auto& published = provider_override_rules();
    auto rules = published ? std::make_shared<ProviderRules>(*published) : std::make_shared<ProviderRules>();
    for (auto& rule : *rules) {
        if (rule.canonical == canonical_library) {
            rule.matcher = std::move(matcher);
            published = std::move(rules);
            return;
        }
    }
    rules->push_back(ProviderOverrideRule{std::move(matcher), std::move(canonical_library)});
    published = std::move(rules);
}

std::string ProcessContext::provider_override(std::string_view library) {
    std::shared_ptr<const ProviderRules> rules;
    {
        std::lock_guard lock(added_provider_mutex());
        rules = provider_override_rules();
    }
    if (!rules) return {};
    for (const auto& rule : *rules) {
        // Preserve the per-call state of mutable matchers without allocating
        // a new vector and a copy of every canonical library on each lookup.
        const auto matcher = rule.matcher;
        if (matcher && matcher(library)) return rule.canonical;
    }
    return {};
}

bool ProcessContext::is_provider_library(std::string_view library) {
    const auto overridden = provider_override(library);
    const std::string_view effective = overridden.empty() ? library : std::string_view(overridden);
    {
        std::lock_guard lock(added_provider_mutex());
        if (added_provider_libraries().contains(effective)) return true;
    }
    if (probe_mode() != ProbeMode::off &&
        (effective.starts_with("/System/Library/Frameworks/") || effective.starts_with("/usr/lib/")))
        return true;
    return effective == libsystem || system_alias(effective) || effective == "/usr/lib/libc++.1.dylib" ||
        effective == "/usr/lib/libobjc.A.dylib" ||
        effective == "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation" ||
        effective == "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation" ||
        effective == "/System/Library/Frameworks/Accelerate.framework/Versions/A/Accelerate" || darwin_framework_library(effective);
}

ObjectStore& ProcessContext::objects() noexcept { return *objects_; }

void ProcessContext::publish_image(ImageRuntimeInfo image, bool unloadable) {
    {
        std::uint64_t text_begin = UINT64_MAX, text_end = 0;
        for (const auto& range : image.code_ranges) {
            text_begin = std::min(text_begin, range.begin);
            text_end = std::max(text_end, range.end);
        }
        if (text_begin >= text_end) text_begin = text_end = 0;
        register_engine_image(engine_, image.header, image.begin, image.end, text_begin, text_end, image.name, unloadable);
    }
    // The engine needs the host path for its file cache. Guest image APIs
    // expose the same path spelling as argv[0] and _dyld_get_image_name.
    image.name = guest_path_string(utf8_path(image.name));
    std::lock_guard lock(mutex_);
    const auto found = std::find_if(images_.begin(), images_.end(), [&](const auto& item) {
        return item.module_id == image.module_id;
    });
    if (found == images_.end()) {
        images_.push_back(std::move(image));
        if (images_.back().bundle) has_bundles.store(true, std::memory_order_release);
    } else {
        *found = std::move(image);
        has_bundles.store(std::ranges::any_of(images_, &ImageRuntimeInfo::bundle), std::memory_order_release);
    }
}

void ProcessContext::retire_bundle(std::uint64_t module_id) {
    std::lock_guard lock(mutex_);
    std::erase_if(images_, [module_id](const auto& image) { return image.bundle && image.module_id == module_id; });
    has_bundles.store(std::ranges::any_of(images_, &ImageRuntimeInfo::bundle), std::memory_order_release);
}

bool ProcessContext::has_bundle_roots(std::uint64_t begin, std::uint64_t end, bool after_finalizers) const {
    const auto inside = [begin, end](std::uint64_t value) { return value >= begin && value < end; };
    std::lock_guard lock(mutex_);
    if (exit_ || threads_seen_ > 1 || std::ranges::any_of(quick_exit_functions_, inside)) return true;
    for (const auto& item : finalizers_) {
        // The bundle's own DSO destructors are about to run. Callbacks
        // registered on behalf of another image must keep the code alive.
        if (inside(item.dso)) {
            if (after_finalizers) return true;
        } else if (inside(item.function) || inside(item.argument)) return true;
    }
    for (const auto& [engine, thread] : threads_) {
        static_cast<void>(engine);
        if (thread->exiting_process || thread->objc_initializing_depth || !thread->objc_exception_handlers.empty())
            return true;
        for (const auto& [function, argument] : thread->finalizers)
            if (inside(function) || inside(argument)) return true;
    }
    return false;
}

std::vector<ImageRuntimeInfo> ProcessContext::images() const {
    std::lock_guard lock(mutex_);
    return images_;
}

bool ProcessContext::has_image_named(std::string_view filename) const {
    std::lock_guard lock(mutex_);
    for (const auto& image : images_) {
        std::string_view path = image.name;
        if (const auto slash = path.find_last_of("/\\"); slash != path.npos) path.remove_prefix(slash + 1);
        if (path == filename) return true;
    }
    return false;
}

void ProcessContext::register_finalizer(std::uint64_t function, std::uint64_t argument,
                                        std::uint64_t dso) {
    if (function == 0) throw std::invalid_argument("null guest finalizer");
    std::lock_guard lock(mutex_);
    finalizers_.push_back({function, argument, dso});
}

void ProcessContext::run_finalizers(std::optional<std::uint64_t> dso, std::uint64_t dso_end) {
    for (;;) {
        if (requested_exit()) return;
        std::optional<Finalizer> selected;
        {
            std::lock_guard lock(mutex_);
            const auto found = std::find_if(finalizers_.rbegin(), finalizers_.rend(), [&](const auto& item) {
                if (!dso || *dso == 0) return true;
                return dso_end ? item.dso >= *dso && item.dso < dso_end : item.dso == *dso;
            });
            if (found == finalizers_.rend()) return;
            selected = *found;
            finalizers_.erase(std::next(found).base());
        }
        const std::array callback_arguments{selected->argument};
        static_cast<void>(EngineAdapter(calling_engine()).call(selected->function, callback_arguments));
    }
}

namespace {
std::atomic<std::int64_t> exit_requested_at{0};   // steady clock nanoseconds, 0 = not yet
bool trace_process() {
    static const bool trace = [] { const auto value = host::process::environment("ALCHEMY_TRACE_PROCESS"); return value && value->starts_with("1"); }();
    return trace;
}
} // namespace

void trace_exit_phase(std::string_view phase) {
    const auto requested = exit_requested_at.load();
    if (!requested || !trace_process()) return;
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    std::fprintf(stderr, "[alchemy process] %llu: %.*s %.2f s after the exit request\n",
                 static_cast<unsigned long long>(host::process::current_pid()), static_cast<int>(phase.size()), phase.data(),
                 static_cast<double>(now - requested) / 1e9);
}

void ProcessContext::print_call_ring() {
    const auto current = current_thread();
    if (!current || current->call_ring.empty()) return;
    const auto size = current->call_ring.size();
    std::string text = "alchemy: the last provider calls of guest thread " + std::to_string(current->identity) + ", oldest first:\n";
    for (std::size_t offset = 0; offset < size; ++offset) {
        const auto& entry = current->call_ring[(current->call_ring_next + offset) % size];
        if (!entry.empty()) text += "  " + entry + "\n";
    }
    if (!current->call_stack.empty()) {
        text += "alchemy: provider calls in progress on that thread, outermost first (the guest code above runs inside them):\n";
        for (const auto& entry : current->call_stack) text += "  " + entry + "\n";
    }
    std::fputs(text.c_str(), stderr);
}

void ProcessContext::request_exit(std::uint32_t status) {
    {
        std::lock_guard lock(mutex_);
        if (exit_) return;
        exit_ = status;
        exiting_.store(true, std::memory_order_release);
    }
    std::int64_t unset = 0;
    exit_requested_at.compare_exchange_strong(unset, std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    // ALCHEMY_TRACE_PROCESS=1: the process ends itself (a process that is
    // killed or crashes says nothing here).
    if (trace_process()) {
        const auto started = host::process::start_time().value_or(0);   // Unix nanoseconds
        const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        std::fprintf(stderr, "[alchemy process] %llu: exits with status %u after %.1f s\n",
                     static_cast<unsigned long long>(host::process::current_pid()), status,
                     started && now > started ? static_cast<double>(now - started) / 1e9 : 0.0);
    }
}

std::optional<std::uint32_t> ProcessContext::requested_exit() const {
    // Dispatch workers and blocking services poll this even when no exit
    // is pending. request_exit publishes the first status, including 0.
    if (!exiting_.load(std::memory_order_acquire)) return std::nullopt;
    std::lock_guard lock(mutex_);
    return exit_;
}

void ProcessContext::record_worker_execution(std::uint64_t instructions, const transmute::JitStats& stats) {
    std::lock_guard lock(mutex_);
    worker_totals_.instructions += instructions;
    worker_totals_.native_guest_instructions += stats.native_guest_instructions;
    worker_totals_.native_blocks += stats.native_blocks;
    worker_totals_.fallback_instructions += stats.fallback_instructions;
}

ExecutionTotals ProcessContext::worker_execution() const {
    std::lock_guard lock(mutex_);
    return worker_totals_;
}

void ProcessContext::set_main_thread_waker(std::function<void()> waker) {
    auto value = waker ? std::make_shared<const std::function<void()>>(std::move(waker)) : nullptr;
    std::lock_guard lock(waker_mutex_);
    main_waker_ = std::move(value);
}

void ProcessContext::wake_main_thread() const {
    std::shared_ptr<const std::function<void()>> waker;
    {
        std::lock_guard lock(waker_mutex_);
        waker = main_waker_;
    }
    // Called outside the lock: a waker may itself queue work or log.
    if (waker) (*waker)();
}

} // namespace alchemy
