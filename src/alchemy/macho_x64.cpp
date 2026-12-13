#include "alchemy/macho_x64.hpp"
#include "alchemy/host/crypto.hpp"
#include "alchemy/runtime_libraries.hpp"
#include "transmute/intrinsics.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <xmmintrin.h>

namespace alchemy {
namespace {

using Word = std::uint64_t;
enum Register : unsigned { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11 };
constexpr std::array integer_args{rdi, rsi, rdx, rcx, r8, r9};
constexpr Word main_return = UINT64_MAX;
constexpr std::string_view libsystem = "/usr/lib/libSystem.B.dylib";
// Interpreter-only call slots outside the lower canonical guest range.
// Only symbols actually bound by this image can be dispatched.
constexpr Word import_base = 0xffff'ffff'ff00'0000ULL;
constexpr auto imports = std::to_array<std::string_view>({
    "_strlen", "_strnlen", "_strcmp", "_strncmp", "_strchr", "_memcpy", "_memmove", "_memset", "_memcmp", "_exit",
    "_malloc", "_calloc", "_realloc", "_free", "_bzero", "___bzero", "___error", "_arc4random_buf", "_getenv",
    "_strtoul", "_puts", "_printf", "_fprintf", "_fputs", "_fwrite", "_dlopen", "_dlsym", "_dlclose", "_dlerror",
    "__tlv_bootstrap", "__tlv_atexit", "___cxa_guard_acquire", "___cxa_guard_release", "___cxa_guard_abort",
    "___cxa_atexit", "_atexit", "__exit"});
constexpr std::size_t maximum = 1024 * 1024;
constexpr std::size_t max_registrations = 65536;
constexpr auto bootstrap = std::find(imports.begin(), imports.end(), "__tlv_bootstrap") - imports.begin();
static_assert(bootstrap < imports.size());

[[noreturn]] void fail(std::string_view reason) {
    throw std::runtime_error("Darwin x86_64: " + std::string(reason));
}

Word mask(unsigned width) { return UINT64_MAX >> (64 - width); }
Word signed_value(Word value, unsigned width) {
    const Word sign = Word{1} << (width - 1);
    return (value ^ sign) - sign;
}

// Each instruction is decoded from protected guest memory. Guest RIP is
// never a host address, even for calls through ld64's indirect stubs.
class Interpreter {
public:
    Interpreter(transmute::ReferenceEngine& memory, DarwinRuntime& runtime, const MachOX64Options& options)
        : memory_(memory), startup_(memory.state()), runtime_(runtime),
          directories_(options.runtime_directories), limit_(options.instruction_limit),
          output_left_(options.output_limit), heap_limit_(options.heap_limit), tls_left_(options.tls_limit) {}

    void load(MachOImage& image, Word base) {
        if (!image.dyld_environment().empty()) fail("unsupported LC_DYLD_ENVIRONMENT");
        if (image.flat_namespace() && !image.dependencies().empty()) fail("unsupported flat namespace");
        for (const auto& dependency : image.dependencies()) {
            if (dependency.reexport) fail("unsupported reexport " + dependency.install_name);
        }
        for (const auto& symbol : image.exports()) {
            if (symbol.reexport_ordinal) fail("unsupported reexport " + symbol.name);
        }
        for (const auto& segment : image.segments()) {
            for (const auto& section : segment.sections) {
                const auto type = section.flags & 0xff;
                if (type == 0xa || type == 0x15)
                    fail("unsupported module finalizer or TLS initializer section " + section.name);
            }
            if (!(segment.initial_permissions & 4)) continue;
            if (segment.initial_permissions != 5) fail("expected read-only executable code");
            const auto start = base + (segment.address - image.preferred_base());
            if (segment.sections.empty()) code_.push_back({start, segment.file_size});
            for (const auto& section : segment.sections) {
                if (!(section.flags & 0x80000400U) && (section.flags & 0xff) != 8) continue;
                const auto offset = section.address - segment.address;
                if (offset > segment.file_size || section.size > segment.file_size - offset)
                    fail("instruction section is not file-backed");
                code_.push_back({start + offset, section.size});
            }
        }
        image.map(memory_, base);
        image.release_file();
        for (const auto& dependency : image.dependencies()) {
            if (dependency.install_name != libsystem) load_library(dependency);
        }
        if (!data_) {
            // Guest errno, pointer variables and two opaque stream tokens.
            data_ = mapping_address(4096);
            memory_.map_memory(data_, 4096);
            memory_.write64(data_ + 8, data_ + 32);
            memory_.write64(data_ + 16, data_ + 48);
        }
        image.bind(memory_, base, [&](std::int32_t ordinal, std::string_view symbol, bool)
                   -> std::optional<Word> {
            if (ordinal <= 0 || static_cast<std::size_t>(ordinal) > image.dependencies().size())
                fail("unsupported import ordinal for " + std::string(symbol));
            const auto& name = image.dependencies()[static_cast<std::size_t>(ordinal) - 1].install_name;
            if (name != libsystem) {
                const auto found = libraries_.find(name);
                if (found == libraries_.end()) return std::nullopt;
                return found->second.image.exported_symbol(symbol, found->second.base);
            }
            for (std::size_t i = 0; i < imports.size(); ++i) {
                if (symbol == imports[i]) {
                    bound_[i] = true;
                    return import_base + i;
                }
            }
            if (symbol == "___stdoutp") return data_ + 8;
            if (symbol == "___stderrp") return data_ + 16;
            return std::nullopt;
        });
        prepare_tls(image, base);
        image.protect(memory_, base);
        const auto entries = image.initializers(memory_, base);
        initializers_.insert(initializers_.end(), entries.begin(), entries.end());
    }

    transmute::RunResult run(Word entry) {
        require_code(entry);
        for (const auto address : initializers_) require_code(address);
        for (const auto address : initializers_) {
            call(address);
            if (exit_) break;
        }
        if (!exit_) call(entry);
        auto status = exit_.value_or(static_cast<std::uint32_t>(regs_[rax]));
        // Darwin tears down the exiting thread before global registrations.
        // Pop first so each callback can safely register another callback.
        while (!immediate_exit_ && (!thread_finalizers_.empty() || !finalizers_.empty())) {
            auto& handlers = thread_finalizers_.empty() ? finalizers_ : thread_finalizers_;
            const auto handler = handlers.back();
            handlers.pop_back();
            exit_.reset();
            call(handler.function, handler.argument);
            if (exit_) status = *exit_;
        }
        return {status, steps_};
    }

private:
    struct Range { Word start, size; };
    struct Finalizer { Word function, argument; };
    struct Descriptor { Word storage, offset; };
    struct Library {
        MachOImage image;
        Word base;
        bool ready{};
        Word handles{};
    };
    transmute::GuestMemory& memory_;
    const transmute::CpuState& startup_;
    DarwinRuntime& runtime_;
    std::span<const std::filesystem::path> directories_;
    std::map<std::string, Library, std::less<>> libraries_;
    std::vector<Word> initializers_;
    Word next_mapping_{0x5000'0000'0000ULL};
    Word limit_, output_left_, steps_{}, rip_{}, instruction_{}, main_sp_{};
    Word heap_limit_, heap_bytes_{}, tls_left_, data_{}, dlerror_{};
    std::map<Word, Word> allocations_;
    std::map<Word, Descriptor> descriptors_;
    std::set<Word> pending_guards_;
    std::vector<Finalizer> thread_finalizers_, finalizers_;
    std::array<Word, 16> regs_{};
    using Vector = std::array<std::uint8_t, 16>;
    std::array<Vector, 16> xmm_{};
    std::vector<Range> code_;
    std::array<bool, imports.size()> bound_{};
    std::optional<std::uint32_t> exit_;
    bool immediate_exit_{}, returned_{}, zero_{}, carry_{}, sign_{}, overflow_{}, parity_{};
    unsigned rex_{};

    Word mapping_address(Word size, Word alignment = 4096, Word phase = 0) {
        constexpr Word end = Word{1} << 47;
        while (next_mapping_ < end && size) {
            const auto base = ((next_mapping_ - phase + alignment - 1) & ~(alignment - 1)) + phase;
            if (base >= end || size > end - base) break;
            next_mapping_ = (base + size + 4095) & ~Word{4095};
            if (memory_.is_range_available(base, size)) return base;
            // Avoid walking through an existing image a page at a time.
            if (const auto region = memory_.query_region(base))
                next_mapping_ = std::max(next_mapping_, (region->base + region->size + 4095) & ~Word{4095});
        }
        fail("guest address space exhausted");
    }

    void prepare_tls(const MachOImage& image, Word base) {
        // A single guest thread can eagerly allocate its own copy of this
        // image's template after rebases and binds, before any constructor.
        // The linker records offsets relative to the first TLS section.
        std::map<Word, const MachOSection*> parts;
        std::vector<Range> descriptors, pointers;
        Word end = 0, alignment = 1, count = 0;
        for (const auto& segment : image.segments()) for (const auto& section : segment.sections) {
            if (!section.size) continue;
            const auto type = section.flags & 0xff;
            if (type == 0x11 || type == 0x12) {
                parts.emplace(section.address, &section);
                alignment = std::max(alignment, Word{1} << section.alignment);
                end = std::max(end, section.address + section.size);
            } else if (type == 0x13 || type == 0x14) {
                count += section.size / (type == 0x13 ? 24 : 8);
                if (count > max_registrations - descriptors_.size()) fail("excessive TLS descriptors");
                (type == 0x13 ? descriptors : pointers).push_back(
                    {base + (section.address - image.preferred_base()), section.size});
            }
        }
        if (!descriptors.empty()) {
            if (parts.empty() || !bound_[bootstrap]) fail("missing TLS template or bootstrap");
            const auto begin = parts.begin()->first;
            const auto size = end - begin;
            if (size > tls_left_) fail("TLS storage limit exceeded");
            tls_left_ -= size;
            const auto storage = mapping_address(size, std::max<Word>(alignment, 4096), begin % alignment);
            memory_.map_memory(storage, size);
            for (const auto& [address, part] : parts) {
                if ((part->flags & 0xff) == 0x11)
                    memory_.copy_bytes(storage + (address - begin), base + (address - image.preferred_base()), part->size);
            }
            for (const auto& table : descriptors) for (Word i = 0; i < table.size; i += 24) {
                const auto address = table.start + i;
                const auto offset = memory_.read64(address + 16);
                if (memory_.read64(address) != import_base + bootstrap || memory_.read64(address + 8))
                    fail("invalid TLS descriptor bootstrap or key");
                if (offset >= size) fail("TLS descriptor offset exceeds template");
                const auto& [start, part] = *std::prev(parts.upper_bound(begin + offset));
                if (begin + offset - start >= part->size) fail("TLS descriptor points into padding");
                descriptors_.emplace(address, Descriptor{storage, offset});
            }
        }
        for (const auto& table : pointers) for (Word i = 0; i < table.size; i += 8) {
            const auto target = memory_.read64(table.start + i);
            if (target && !descriptors_.contains(target)) fail("unresolved TLS descriptor pointer");
        }
    }

    Word thread_local_address(Word address) const {
        const auto found = descriptors_.find(address);
        if (found == descriptors_.end() || memory_.read64(address) != import_base + bootstrap ||
            memory_.read64(address + 8) || memory_.read64(address + 16) != found->second.offset)
            fail("unrecognized or modified TLS descriptor");
        return found->second.storage + found->second.offset;
    }

    void load_library(const MachODependency& dependency) {
        const auto& name = dependency.install_name;
        if (const auto found = libraries_.find(name); found != libraries_.end()) {
            if (!found->second.ready) fail("cyclic dependency " + name);
            return;
        }
        // Only project runtime identities can supply non-libSystem code.
        // Never open a host library named by a Mach-O load command.
        const auto* identity = runtime_library_identity(name);
        const auto file = identity ? find_runtime_library(*identity, directories_) : std::filesystem::path{};
        if (file.empty()) {
            if (dependency.weak) return;
            fail("unsupported or missing dependency " + name);
        }
        verify_runtime_library(*identity, file, directories_);
        auto image = MachOImage::load(file, MachOArchitecture::x86_64);
        if (!image.is_dylib() || image.install_name() != name) fail("runtime identity mismatch for " + name);
        const auto base = mapping_address(image.image_size());
        auto& library = libraries_.emplace(name, Library{std::move(image), base}).first->second;
        load(library.image, base);
        library.ready = true;
    }

    void push(Word value) {
        regs_[rsp] -= 8;
        memory_.write64(regs_[rsp], value);
    }
    Word pop() {
        const auto value = memory_.read64(regs_[rsp]);
        regs_[rsp] += 8;
        return value;
    }
    void return_from_call() {
        const bool outer = regs_[rsp] == main_sp_;
        rip_ = pop();
        if (outer) {
            if (rip_ != main_return) fail("invalid outer return address");
            returned_ = true;
        }
    }

    void call(Word entry, std::optional<Word> callback_argument = {}) {
        // DarwinRuntime has already constructed argv, envp and apple in
        // guest memory. A SysV call pushes an eight-byte return address
        // below the aligned stack, leaving the 128-byte red zone free.
        regs_.fill(0);
        xmm_.fill({});
        if (callback_argument) regs_[rdi] = *callback_argument;
        else for (unsigned i = 0; i < 4; ++i) regs_[integer_args[i]] = startup_.x[i];
        regs_[rsp] = startup_.sp;
        push(main_return);
        main_sp_ = regs_[rsp];
        rip_ = entry;
        returned_ = zero_ = carry_ = sign_ = overflow_ = parity_ = false;
        while (!returned_ && !exit_) {
            if (steps_ == limit_) fail("instruction limit exceeded");
            ++steps_;
            instruction_ = rip_;
            try {
                const auto slot = rip_ - import_base;
                if (slot < imports.size() && bound_[slot]) {
                    if ((regs_[rsp] & 15) != 8) fail("misaligned libSystem call stack");
                    regs_[rax] = library_call(imports[slot]);
                    if (!exit_) return_from_call();
                } else {
                    step();
                }
            } catch (const std::runtime_error& error) {
                std::ostringstream message;
                message << error.what() << " at guest RIP 0x" << std::hex << instruction_;
                throw std::runtime_error(message.str());
            }
        }
    }

    Word argument(std::size_t i) const {
        if (i < integer_args.size()) return regs_[integer_args[i]];
        // First stack argument is directly above the saved return PC.
        return memory_.read64(regs_[rsp] + 8 * (i - integer_args.size() + 1));
    }

    std::string string(Word address) const {
        bool terminated = false;
        const auto bytes = memory_.read_string(address, 1, maximum, &terminated);
        if (!terminated) fail("unterminated or excessive guest string");
        return {bytes.begin(), bytes.end()};
    }

    Word error(std::uint32_t code) {
        memory_.write32(data_, code);
        return 0;
    }

    void deallocate(Word address) {
        if (!address) return;
        const auto found = allocations_.find(address);
        if (found == allocations_.end()) fail("invalid guest free");
        memory_.unmap_memory(address);
        heap_bytes_ -= found->second;
        allocations_.erase(found);
    }

    Word allocate(Word size, Word old = 0) {
        // The reference backend supplies a private, zero-filled, non-executable
        // mapping per allocation. A freed block is immediately inaccessible.
        const auto existing = allocations_.find(old);
        if (old && existing == allocations_.end()) fail("invalid guest realloc");
        const Word previous = old ? existing->second : 0;
        size = std::max<Word>(size, 1);
        if (size > heap_limit_ - (heap_bytes_ - previous) || (!old && allocations_.size() >= 65536))
            return error(12); // ENOMEM
        const auto address = mapping_address(size);
        try { memory_.map_memory(address, size); }
        catch (const std::bad_alloc&) { return error(12); }
        if (old) {
            memory_.copy_bytes(address, old, std::min(size, previous));
            deallocate(old);
        }
        allocations_.emplace(address, size);
        heap_bytes_ += size;
        return address;
    }

    Word strtoul(Word start, Word end, unsigned radix) {
        if (radix == 1 || radix > 36) return error(22);
        const auto input = string(start);
        const auto first = input.data(), last = first + input.size();
        auto p = first;
        while (p != last && (*p == ' ' || (*p >= '\t' && *p <= '\r'))) ++p;
        const bool negative = p != last && *p == '-';
        if (negative || (p != last && *p == '+')) ++p;
        if ((radix == 0 || radix == 16) && last - p >= 3 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
            ((p[2] >= '0' && p[2] <= '9') || (p[2] >= 'a' && p[2] <= 'f') || (p[2] >= 'A' && p[2] <= 'F'))) {
            radix = 16;
            p += 2;
        }
        if (!radix) radix = p != last && *p == '0' ? 8U : 10U;
        Word value{};
        const auto result = std::from_chars(p, last, value, static_cast<int>(radix));
        if (end) memory_.write64(end, result.ptr == p ? start : start + static_cast<Word>(result.ptr - first));
        if (result.ec == std::errc::result_out_of_range) {
            error(34); // ERANGE
            return UINT64_MAX;
        }
        return negative ? 0 - value : value;
    }

    Word dynamic_lookup(std::string_view call, Word handle, Word symbol) {
        // dlopen only acquires handles to verified startup dependencies.
        // These libraries stay loaded because their parent image imports them.
        if (call == "_dlerror") return std::exchange(dlerror_, 0);
        const auto failed = [&](std::string_view message) {
            dlerror_ = data_ + 128;
            memory_.write_bytes(dlerror_, {reinterpret_cast<const std::uint8_t*>(message.data()), message.size()});
            memory_.write8(dlerror_ + message.size(), 0);
            return call == "_dlclose" ? Word{UINT32_MAX} : Word{0};
        };
        if (call == "_dlopen") {
            if (!handle || (symbol & ~Word{0x1f}) || (symbol & 3) == 3) return failed("unsupported dlopen mode");
            auto found = libraries_.find(string(handle));
            if (found == libraries_.end()) return failed("library not loaded");
            ++found->second.handles;
            return found->second.base;
        }
        for (auto& [name, library] : libraries_) {
            if (library.base != handle || !library.handles) continue;
            if (call == "_dlclose") { --library.handles; return 0; }
            if (auto address = library.image.exported_symbol("_" + string(symbol), library.base))
                return descriptors_.contains(*address) ? thread_local_address(*address) : *address;
            return failed("symbol not found");
        }
        return failed("invalid library handle");
    }

    unsigned stream(Word token) const {
        if (token == data_ + 32) return 1;
        if (token == data_ + 48) return 2;
        fail("unsupported guest stream");
    }

    Word library_call(std::string_view name) {
        const auto a = argument(0), b = argument(1), n = argument(2);
        if (name == "__tlv_bootstrap") return thread_local_address(a);
        if (name == "_atexit" || name == "___cxa_atexit" || name == "__tlv_atexit") {
            require_code(a);
            if (thread_finalizers_.size() + finalizers_.size() >= max_registrations)
                fail("excessive finalizer registrations");
            auto& handlers = name == "__tlv_atexit" ? thread_finalizers_ : finalizers_;
            handlers.push_back({a, name == "_atexit" ? 0 : b});
            return 0;
        }
        if (name.starts_with("___cxa_guard_")) {
            const auto region = memory_.query_region(a);
            if ((a & 7) || !region || !region->writable || region->size - (a - region->base) < 8)
                fail("invalid static initialization guard");
            if (name == "___cxa_guard_acquire") {
                if (memory_.read8(a)) return 0;
                if (pending_guards_.size() >= max_registrations) fail("excessive static initialization guards");
                if (!pending_guards_.insert(a).second) fail("recursive static initialization");
                return 1;
            }
            if (!pending_guards_.erase(a)) fail("unacquired static initialization guard");
            if (name == "___cxa_guard_release") memory_.write8(a, 1);
            return 0;
        }
        if (name == "_malloc") return allocate(a);
        if (name == "_calloc") return a && b > UINT64_MAX / a ? error(12) : allocate(a * b);
        if (name == "_realloc") return allocate(b, a);
        if (name == "_free") { deallocate(a); return 0; }
        if (name == "___error") return data_;
        if (name == "_strtoul") return strtoul(a, b, static_cast<unsigned>(n));
        if (name == "_getenv") {
            const auto key = string(a);
            if (key.empty() || key.find('=') != std::string::npos) return 0;
            // Startup places the apple vector immediately after envp's
            // terminator. Keep the search inside envp even if a guest
            // overwrites that terminator.
            for (Word cursor = startup_.x[2]; cursor + 8 < startup_.x[3]; cursor += 8) {
                const auto entry = memory_.read64(cursor);
                if (!entry) break;
                const auto value = string(entry);
                if (value.size() > key.size() && value[key.size()] == '=' && value.starts_with(key))
                    return entry + key.size() + 1;
            }
            return 0;
        }
        if (name == "_bzero" || name == "___bzero") {
            if (b > maximum) fail("excessive guest memory operation");
            if (b) memory_.fill_bytes(a, 0, b);
            return 0;
        }
        if (name == "_arc4random_buf") {
            if (b > maximum) fail("excessive guest random request");
            std::vector<std::uint8_t> bytes(b);
            if (b && !host::crypto::random(std::as_writable_bytes(std::span(bytes)))) fail("entropy provider failed");
            if (b) memory_.write_bytes(a, bytes);
            return 0;
        }
        if (name.starts_with("_dl")) return dynamic_lookup(name, a, b);
        if (name == "_printf" || name == "_puts") return print(1, name == "_puts", 0);
        if (name == "_fprintf") return print(stream(a), false, 1);
        if (name == "_fputs") {
            const auto text = string(a);
            const auto count = emit(stream(b), {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
            return count == text.size() ? 0 : UINT32_MAX;
        }
        if (name == "_fwrite") {
            if (!b || !n) return 0;
            if (n > maximum / b) fail("excessive guest write");
            std::vector<std::uint8_t> bytes(b * n);
            memory_.read_bytes(a, bytes);
            return emit(stream(argument(3)), bytes) / b;
        }
        if (name == "_exit" || name == "__exit") {
            exit_ = static_cast<std::uint32_t>(a);
            immediate_exit_ = name == "__exit";
            return 0;
        }
        if (name == "_memcpy" || name == "_memmove" || name == "_memset" || name == "_memcmp") {
            if (n > maximum) fail("excessive guest memory operation");
            if (!n) return name == "_memcmp" ? 0 : a;
            // Snapshot before any stores so overlapping memmove is correct.
            std::vector<std::uint8_t> bytes(n);
            if (name == "_memcmp") {
                memory_.read_bytes(a, bytes);
                std::vector<std::uint8_t> other(n);
                memory_.read_bytes(b, other);
                const auto [left, right] = std::mismatch(bytes.begin(), bytes.end(), other.begin());
                return left == bytes.end() ? 0 : static_cast<std::uint32_t>(*left - *right);
            }
            if (name == "_memset") std::fill(bytes.begin(), bytes.end(), static_cast<std::uint8_t>(b));
            else memory_.read_bytes(b, bytes);
            memory_.write_bytes(a, bytes);
            return a;
        }
        const bool compare = name == "_strcmp" || name == "_strncmp";
        const auto bound = name == "_strncmp" ? n : name == "_strnlen" ? b : UINT64_MAX;
        for (Word i = 0; i < bound; ++i) {
            if (i == maximum) fail("excessive guest string");
            const auto byte = memory_.read8(a + i);
            if (compare) {
                const auto rhs = memory_.read8(b + i);
                if (byte != rhs) return static_cast<std::uint32_t>(byte - rhs);
            } else if (name == "_strchr" && byte == static_cast<std::uint8_t>(b)) return a + i;
            if (!byte) return compare || name == "_strchr" ? 0 : i;
        }
        return compare ? 0 : bound;
    }

    Word print(unsigned descriptor, bool puts, std::size_t index) {
        if (!puts && (regs_[rax] & 255) != 0) fail("unsupported vector arguments to printf");
        auto format = string(argument(index));
        std::string text;
        if (puts) {
            text = std::move(format);
            text += '\n';
        } else {
            std::size_t next = index + 1;
            for (std::size_t i = 0; i < format.size(); ++i) {
                if (format[i] != '%') text += format[i];
                else if (++i == format.size()) fail("incomplete printf conversion");
                else if (format[i] == '%') text += '%';
                else if (format[i] == 's') text += string(argument(next++));
                else if (format[i] == 'c') text += static_cast<char>(argument(next++) & 255);
                else {
                    // Darwin is LP64 even when the host is Win64 (LLP64).
                    unsigned bits = 32;
                    if (format[i] == 'l' || format[i] == 'z') {
                        bits = 64;
                        if (format[i++] == 'l' && i < format.size() && format[i] == 'l') ++i;
                        if (i == format.size()) fail("incomplete printf conversion");
                    }
                    const auto value = argument(next++) & mask(bits);
                    if (format[i] == 'd' || format[i] == 'i')
                        text += std::to_string(std::bit_cast<std::int64_t>(signed_value(value, bits)));
                    else if (format[i] == 'u') text += std::to_string(value);
                    else if (format[i] == 'x' || format[i] == 'X') {
                        std::ostringstream stream;
                        if (format[i] == 'X') stream << std::uppercase;
                        stream << std::hex << value;
                        text += stream.str();
                    } else fail(std::string("unsupported printf conversion %") + format[i]);
                }
                if (text.size() > maximum) fail("excessive formatted output");
            }
        }
        const auto count = emit(descriptor, {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
        return count == text.size() ? count : UINT32_MAX;
    }

    Word emit(unsigned descriptor, std::span<const std::uint8_t> bytes) {
        if (bytes.size() > output_left_) fail("output limit exceeded");
        const auto writer = runtime_.output_writer();
        const auto requested = bytes.size();
        while (!bytes.empty()) {
            const auto result = writer(descriptor, bytes);
            if (result.bytes_written > bytes.size()) fail("invalid output byte count");
            output_left_ -= result.bytes_written;
            bytes = bytes.subspan(result.bytes_written);
            if (!result.bytes_written || result.error) {
                error(result.error ? result.error : 5);
                break;
            }
        }
        return requested - bytes.size();
    }

    void syscall() {
        // Only Darwin BSD exit/write. The existing supervisor bridge
        // checks guest ranges and allows output on descriptors 1 and 2.
        if (regs_[rax] != 0x02000001 && regs_[rax] != 0x02000004)
            fail("unsupported Darwin syscall " + std::to_string(regs_[rax]));
        const auto fd = static_cast<std::uint32_t>(regs_[rdi]);
        if (regs_[rax] == 0x02000004 && (fd == 1 || fd == 2) && regs_[rdx] > output_left_)
            fail("output limit exceeded");
        transmute::CpuState state{};
        state.x[16] = regs_[rax] & 0xffffff;
        state.x[0] = regs_[rdi];
        state.x[1] = regs_[rsi];
        state.x[2] = regs_[rdx];
        exit_ = runtime_.supervisor_call({instruction_, 0x80}, state, memory_);
        immediate_exit_ = exit_.has_value();
        regs_[rcx] = rip_;
        regs_[r11] = 0x202U | Word{carry_} | (parity_ << 2) | (zero_ << 6) | (sign_ << 7) | (overflow_ << 11);
        regs_[rax] = state.x[0];
        regs_[rdx] = state.x[1];
        carry_ = (state.nzcv & (1U << 29)) != 0;
        if (!exit_ && !carry_) output_left_ -= regs_[rax];
    }

    void require_code(Word pc) const {
        if (std::none_of(code_.begin(), code_.end(), [&](Range region) {
                return pc >= region.start && pc - region.start < region.size;
            })) fail("instruction fetch outside executable file-backed code");
    }
    unsigned fetch() {
        if (rip_ - instruction_ >= 15) fail("overlong instruction");
        require_code(rip_);
        return memory_.read8(rip_++);
    }
    Word immediate(unsigned bits) {
        Word value = 0;
        for (unsigned i = 0; i < bits; i += 8) value |= Word{fetch()} << i;
        return value;
    }
    Word displacement(unsigned bits) { return signed_value(immediate(bits), bits); }

    // RIP-relative addressing uses the end of the entire instruction,
    // including any immediate bytes that follow ModR/M and displacement.
    struct Operand {
        unsigned index{};
        bool memory{};
        Word base{};
        bool relative{};
    };
    struct ModRM { unsigned reg; Operand rm; };
    ModRM decode() {
        const unsigned byte = fetch(), mode = byte >> 6, rm = byte & 7;
        const unsigned reg = ((byte >> 3) & 7) | ((rex_ & 4) << 1);
        const unsigned base = rm | ((rex_ & 1) << 3);
        if (mode == 3) return {reg, {base}};
        Operand operand{0, true};
        if (rm == 4) {
            const unsigned sib = fetch(), index = ((sib >> 3) & 7) | ((rex_ & 2) << 2);
            if (index != rsp) operand.base += regs_[index] << (sib >> 6);
            if (mode == 0 && (sib & 7) == 5) operand.base += displacement(32);
            else operand.base += regs_[(sib & 7) | ((rex_ & 1) << 3)];
        } else if (mode == 0 && rm == 5) {
            operand.relative = true;
            operand.base = displacement(32);
        } else operand.base = regs_[base];
        if (mode == 1) operand.base += displacement(8);
        if (mode == 2) operand.base += displacement(32);
        return {reg, operand};
    }
    Word address(Operand operand) const {
        if (!operand.memory) fail("expected memory operand");
        return operand.base + (operand.relative ? rip_ : 0);
    }
    Word read(Operand operand, unsigned width) const {
        if (!operand.memory) {
            if (width == 8 && !rex_ && operand.index >= 4) return (regs_[operand.index - 4] >> 8) & 255;
            return regs_[operand.index] & mask(width);
        }
        const auto at = address(operand);
        if (width == 8) return memory_.read8(at);
        if (width == 16) {
            std::array<std::uint8_t, 2> bytes{};
            memory_.read_bytes(at, bytes);
            return bytes[0] | (Word{bytes[1]} << 8);
        }
        if (width == 32) return memory_.read32(at);
        return memory_.read64(at);
    }
    void write(Operand operand, Word value, unsigned width) {
        if (!operand.memory) {
            if (width == 8) {
                const bool high = !rex_ && operand.index >= 4;
                auto& dest = regs_[high ? operand.index - 4 : operand.index];
                const unsigned shift = high ? 8 : 0;
                dest = (dest & ~(Word{255} << shift)) | ((value & 255) << shift);
            } else if (width == 16) {
                auto& dest = regs_[operand.index];
                dest = (dest & ~Word{0xffff}) | (value & 0xffff);
            } else regs_[operand.index] = value & mask(width); // 32-bit writes zero extend
            return;
        }
        const auto at = address(operand);
        if (width == 8) memory_.write8(at, static_cast<std::uint8_t>(value));
        else if (width == 16) {
            const std::array bytes{static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8)};
            memory_.write_bytes(at, bytes);
        }
        else if (width == 32) memory_.write32(at, static_cast<std::uint32_t>(value));
        else memory_.write64(at, value);
    }

    bool condition(unsigned code) const {
        const std::array conditions{overflow_, carry_, zero_, carry_ || zero_, sign_, parity_,
                                    sign_ != overflow_, zero_ || (sign_ != overflow_)};
        return conditions[(code >> 1) & 7] != ((code & 1) != 0);
    }

    void result_flags(Word value, unsigned width) {
        zero_ = value == 0;
        sign_ = ((value >> (width - 1)) & 1) != 0;
        parity_ = std::popcount(value & 255) % 2 == 0;
    }

    enum Operation : unsigned { add, bit_or, adc, sbb, bit_and, sub, bit_xor, cmp, test };
    void arithmetic(unsigned operation, Operand dest, Word rhs, unsigned width) {
        const Word lhs = read(dest, width), sign = Word{1} << (width - 1);
        rhs &= mask(width);
        Word value{};
        const Word carry_in = carry_ && (operation == adc || operation == sbb);
        carry_ = overflow_ = false;
        switch (operation) {
        case add: case adc:
            value = (lhs + rhs + carry_in) & mask(width);
            carry_ = value < lhs || (carry_in && value == lhs);
            overflow_ = (~(lhs ^ rhs) & (lhs ^ value) & sign) != 0;
            break;
        case sub: case cmp: case sbb:
            value = (lhs - rhs - carry_in) & mask(width);
            carry_ = lhs < rhs || (carry_in && lhs == rhs);
            overflow_ = ((lhs ^ rhs) & (lhs ^ value) & sign) != 0;
            break;
        case bit_and: case test: value = lhs & rhs; break;
        case bit_or: value = lhs | rhs; break;
        case bit_xor: value = lhs ^ rhs; break;
        default: fail("unsupported arithmetic instruction");
        }
        result_flags(value, width);
        if (operation != cmp && operation != test) write(dest, value, width);
    }

    void multiply(Operand dest, Word lhs, Word rhs, unsigned bits) {
        lhs = signed_value(lhs & mask(bits), bits);
        rhs = signed_value(rhs & mask(bits), bits);
        const auto magnitude = [](Word x) { return x >> 63 ? 0 - x : x; };
        const Word maximum_value = (Word{1} << (bits - 1)) - 1 + ((lhs ^ rhs) >> 63);
        overflow_ = carry_ = rhs && magnitude(lhs) > maximum_value / magnitude(rhs);
        write(dest, lhs * rhs, bits);
    }

    // The byte forms use AH:AL, including with a REX prefix. All other
    // widths use the matching part of RDX:RAX.
    void write_pair(Word low, Word high, unsigned bits) {
        if (bits == 8) return write({rax}, (low & 255) | (high << 8), 16);
        write({rax}, low, bits);
        write({rdx}, high, bits);
    }

    void multiply_wide(Word rhs, unsigned bits, bool is_signed) {
        const auto lhs = read({rax}, bits);
        const Word sign = Word{1} << (bits - 1);
        Word high{};
        const Word low = bits == 64 ? transmute::multiply_128(lhs, rhs, &high) : lhs * rhs;
        if (bits < 64) high = low >> bits;
        // Sign extending an operand subtracts 2^bits from its unsigned
        // value. Correct only the high half, entirely in unsigned arithmetic.
        if (is_signed) {
            if (lhs & sign) high -= rhs;
            if (rhs & sign) high -= lhs;
            high &= mask(bits);
        }
        carry_ = overflow_ = high != (is_signed && (low & sign) ? mask(bits) : 0);
        write_pair(low, high, bits);
    }

    void divide(Word divisor, unsigned bits, bool is_signed) {
        if (!divisor) fail("division by zero");
        const Word sign = Word{1} << (bits - 1), full = mask(bits);
        Word low = read({rax}, bits);
        Word high = bits == 8 ? (regs_[rax] >> 8) & 255 : read({rdx}, bits);
        const bool negative = is_signed && (high & sign);
        const bool negative_divisor = is_signed && (divisor & sign);
        if (negative) {
            low = (0 - low) & full;
            high = (~high + (low == 0)) & full;
        }
        if (negative_divisor) divisor = (0 - divisor) & full;
        // Reject an oversized quotient before issuing the host divide.
        // This also covers a signed minimum dividend without negating it
        // in a signed host type. Leave guest registers intact on error.
        if (high >= divisor) fail("division overflow");
        Word quotient{}, remainder{};
        if (bits == 64) quotient = transmute::divide_128(high, low, divisor, &remainder);
        else {
            const auto dividend = (high << bits) | low;
            quotient = dividend / divisor;
            remainder = dividend % divisor;
        }
        const bool negative_quotient = negative != negative_divisor;
        if (is_signed && quotient > (negative_quotient ? sign : sign - 1)) fail("division overflow");
        write_pair(negative_quotient ? 0 - quotient : quotient, negative ? 0 - remainder : remainder, bits);
    }

    void shift(Operand dest, unsigned op, Word count, unsigned bits) {
        count &= bits == 64 ? 63 : 31;
        const auto lhs = read(dest, bits);
        Word value = lhs;
        if (op <= 1) {
            const auto amount = count % bits;
            if (amount) {
                const auto left = op == 0 ? amount : bits - amount;
                value = ((lhs << left) | (lhs >> (bits - left))) & mask(bits);
            }
            if (count) {
                carry_ = (op == 0 ? value & 1 : value >> (bits - 1)) != 0;
                if (count == 1) overflow_ = op == 0 ? (((value >> (bits - 1)) != 0) != carry_) :
                    (((value >> (bits - 1)) ^ (value >> (bits - 2))) & 1) != 0;
            }
        } else if (op == 4 || op == 5 || op == 7) {
            if (count) {
                if (op == 4) {
                    value = (lhs << count) & mask(bits);
                    carry_ = count <= bits && ((lhs >> (bits - count)) & 1);
                } else {
                    const auto extended = op == 7 ? signed_value(lhs, bits) : lhs;
                    value = extended >> count;
                    if (extended >> 63 && op == 7) value |= UINT64_MAX << (64 - count);
                    value &= mask(bits);
                    carry_ = ((extended >> (count - 1)) & 1) != 0;
                }
                result_flags(value, bits);
                if (count == 1) overflow_ = op == 4 ? sign_ != carry_ : op == 5 && (lhs >> (bits - 1));
            }
        } else fail("unsupported shift instruction");
        write(dest, value, bits);
    }

    Vector vector_source(Operand source, std::size_t count, bool aligned = false) const {
        if (!source.memory) return xmm_[source.index];
        const auto at = address(source);
        if (aligned && (at & 15)) fail("misaligned XMM load");
        Vector result{};
        memory_.read_bytes(at, std::span(result).first(count));
        return result;
    }

    template<typename T>
    static T lane(const Vector& value, unsigned index = 0) {
        T result;
        std::memcpy(&result, value.data() + index * sizeof(T), sizeof(T));
        return result;
    }

    template<typename T>
    static void set_lane(Vector& value, T element, unsigned index = 0) {
        std::memcpy(value.data() + index * sizeof(T), &element, sizeof(T));
    }

    template<typename Float>
    void scalar(unsigned opcode, unsigned field, Operand source) {
        // The guest starts in the default masked, round-to-nearest SSE
        // environment. Neither host rounding modes nor guest exception flags
        // should leak across an emulated instruction.
        struct Environment {
            unsigned saved{_mm_getcsr()};
            Environment() { _mm_setcsr(0x1f80); }
            ~Environment() { _mm_setcsr(saved); }
        } environment;
        auto& dest = xmm_[field];
        if (opcode == 0x2a) {
            const auto bits = rex_ & 8 ? 64U : 32U;
            const auto integer = std::bit_cast<std::int64_t>(signed_value(read(source, bits), bits));
            return set_lane(dest, static_cast<Float>(integer));
        }
        const auto lhs = lane<Float>(dest);
        const auto rhs = lane<Float>(vector_source(source, sizeof(Float)));
        switch (opcode) {
        case 0x2e: case 0x2f: {
            const bool unordered = std::isnan(lhs) || std::isnan(rhs);
            overflow_ = sign_ = false;
            parity_ = unordered;
            carry_ = unordered || lhs < rhs;
            zero_ = unordered || lhs == rhs;
            return;
        }
        case 0x58: return set_lane(dest, lhs + rhs);
        case 0x59: return set_lane(dest, lhs * rhs);
        case 0x5a:
            if constexpr (sizeof(Float) == 4) return set_lane(dest, static_cast<double>(rhs));
            else return set_lane(dest, static_cast<float>(rhs));
        case 0x5c: return set_lane(dest, lhs - rhs);
        case 0x5e: return set_lane(dest, lhs / rhs);
        default: fail("unsupported scalar SSE instruction");
        }
    }

    bool simd(unsigned prefix, unsigned opcode);
    void step();
};

bool Interpreter::simd(unsigned prefix, unsigned opcode) {
    const bool single = prefix == 0xf3, twice = prefix == 0xf2, packed = prefix == 0x66;
    if (opcode == 0x10 || opcode == 0x11 || ((!single && !twice) && (opcode == 0x28 || opcode == 0x29)) ||
        ((packed || single) && (opcode == 0x6f || opcode == 0x7f))) {
        const auto [field, rm] = decode();
        const bool aligned = opcode == 0x28 || opcode == 0x29 || (packed && (opcode == 0x6f || opcode == 0x7f));
        const auto count = opcode > 0x11 ? 16U : single ? 4U : twice ? 8U : 16U;
        if (opcode == 0x10 || opcode == 0x28 || opcode == 0x6f) {
            // Legacy MOVSS/MOVSD merge a register source and zero the
            // remaining lanes for a memory source.
            if (rm.memory) xmm_[field] = vector_source(rm, count, aligned);
            else if (field != rm.index) std::copy_n(xmm_[rm.index].begin(), count, xmm_[field].begin());
        } else if (rm.memory) {
            const auto at = address(rm);
            if (aligned && (at & 15)) fail("misaligned XMM store");
            memory_.write_bytes(at, std::span(xmm_[field]).first(count));
        } else if (field != rm.index) std::copy_n(xmm_[field].begin(), count, xmm_[rm.index].begin());
        return true;
    }
    if (packed && (opcode == 0x6e || opcode == 0x7e)) {
        const auto [field, rm] = decode();
        const unsigned width = rex_ & 8 ? 64 : 32;
        if (opcode == 0x6e) {
            xmm_[field] = {};
            set_lane(xmm_[field], read(rm, width));
        } else write(rm, lane<Word>(xmm_[field]), width);
        return true;
    }
    if ((single && opcode == 0x7e) || (packed && opcode == 0xd6)) {
        const auto [field, rm] = decode();
        const auto value = lane<Word>(single ? vector_source(rm, 8) : xmm_[field]);
        if (!single && rm.memory) write(rm, value, 64);
        else {
            auto& target = xmm_[single ? field : rm.index];
            target = {};
            set_lane(target, value);
        }
        return true;
    }
    if (packed && opcode == 0x3a) {
        const auto operation = fetch();
        const auto [field, rm] = decode();
        const auto index = immediate(8);
        if (operation == 0x20) { // PINSRB names a 32-bit register, never AH.
            xmm_[field][index & 15] = static_cast<std::uint8_t>(read(rm, rm.memory ? 8 : 32));
        } else if (operation == 0x16) {
            if (rex_ & 8) write(rm, lane<Word>(xmm_[field], static_cast<unsigned>(index & 1)), 64);
            else write(rm, lane<std::uint32_t>(xmm_[field], static_cast<unsigned>(index & 3)), 32);
        } else fail("unsupported 0F 3A instruction");
        return true;
    }
    if (((!prefix || packed) && opcode >= 0x54 && opcode <= 0x57) ||
        (packed && (opcode == 0x76 || opcode == 0xdb || opcode == 0xdf || opcode == 0xeb ||
                    opcode == 0xef || opcode == 0xfa || opcode == 0xfe))) {
        const auto [field, rm] = decode();
        const auto source = vector_source(rm, 16, true);
        for (unsigned i = 0; i < 4; ++i) {
            const auto rhs = lane<std::uint32_t>(source, i);
            auto lhs = lane<std::uint32_t>(xmm_[field], i);
            switch (opcode) {
            case 0x54: case 0xdb: lhs &= rhs; break;
            case 0x55: case 0xdf: lhs = ~lhs & rhs; break;
            case 0x56: case 0xeb: lhs |= rhs; break;
            case 0x57: case 0xef: lhs ^= rhs; break;
            case 0x76: lhs = lhs == rhs ? UINT32_MAX : 0; break;
            case 0xfa: lhs -= rhs; break;
            case 0xfe: lhs += rhs; break;
            }
            set_lane(xmm_[field], lhs, i);
        }
        return true;
    }
    if (((!prefix || packed) && (opcode == 0x2e || opcode == 0x2f)) ||
        ((single || twice) && (opcode == 0x2a || opcode == 0x58 || opcode == 0x59 ||
                               opcode == 0x5a || opcode == 0x5c || opcode == 0x5e))) {
        const auto [field, rm] = decode();
        if (single || !prefix) scalar<float>(opcode, field, rm);
        else scalar<double>(opcode, field, rm);
        return true;
    }
    return false;
}

void Interpreter::step() {
    auto op = fetch();
    // Clang emits repeated operand-size prefixes and a CS override on
    // alignment NOPs. CS has no base in 64-bit mode.
    while (op == 0x2e) op = fetch();
    const bool word_prefix = op == 0x66;
    while (op == 0x66 || op == 0x2e) op = fetch();
    const auto repeat = op == 0xf2 || op == 0xf3 ? op : 0;
    if (repeat) op = fetch();
    rex_ = 0;
    if ((op & 0xf0) == 0x40) {
        rex_ = op;
        op = fetch();
    }
    const unsigned width = (rex_ & 8) ? 64 : word_prefix ? 16 : 32;
    const unsigned imm_width = std::min(width, 32U);
    const unsigned reg = (op & 7) | ((rex_ & 1) << 3);
    if (repeat && (word_prefix || op != 0x0f)) fail("unsupported repeat prefix");
    if (word_prefix && ((op >= 0x50 && op <= 0x5f) || op == 0x68 || op == 0x6a || op == 0xc3 || op == 0xc9))
        fail("unsupported 16-bit stack operation");
    if (op >= 0x50 && op <= 0x57) return push(regs_[reg]);
    if (op >= 0x58 && op <= 0x5f) { regs_[reg] = pop(); return; }
    if (op >= 0xb8 && op <= 0xbf) return write({reg}, immediate(width), width);
    if (op >= 0xb0 && op <= 0xb7) return write({reg}, immediate(8), 8);
    if (op >= 0x90 && op <= 0x97) {
        if (reg != rax) {
            const auto old = regs_[rax];
            write({rax}, regs_[reg], width);
            write({reg}, old, width);
        }
        return;
    }
    if (op >= 0x70 && op <= 0x7f) {
        const auto delta = displacement(8);
        if (condition(op)) rip_ += delta;
        return;
    }
    if (op < 0x40 && (op & 7) <= 5) { // ALU r/m,reg or reg,r/m or accumulator,imm
        const unsigned bits = (op & 1) ? width : 8;
        if (op & 4) return arithmetic(op >> 3, {rax}, displacement(std::min(bits, 32U)), bits);
        const auto [field, rm] = decode();
        const Operand src{field};
        return (op & 2) ? arithmetic(op >> 3, src, read(rm, bits), bits)
                        : arithmetic(op >> 3, rm, read(src, bits), bits);
    }
    switch (op) {
    case 0x63: {
        const auto [field, rm] = decode();
        return write({field}, signed_value(read(rm, imm_width), imm_width), width);
    }
    case 0x98: return write({rax}, signed_value(read({rax}, width / 2), width / 2), width);
    case 0x99: return write({rdx}, (regs_[rax] >> (width - 1)) & 1 ? mask(width) : 0, width);
    case 0x69: case 0x6b: {
        const auto [field, rm] = decode();
        const auto factor = displacement(op == 0x69 ? imm_width : 8);
        return multiply({field}, read(rm, width), factor, width);
    }
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        const auto [field, rm] = decode();
        const auto count = op <= 0xc1 ? immediate(8) : op & 2 ? regs_[rcx] : 1;
        return shift(rm, field & 7, count, op & 1 ? width : 8);
    }
    case 0xa8: case 0xa9:
        return arithmetic(test, {rax}, displacement(op == 0xa8 ? 8 : imm_width), op == 0xa8 ? 8 : width);
    case 0xf6: case 0xf7: {
        const auto [field, rm] = decode();
        const unsigned bits = op == 0xf6 ? 8 : width;
        if ((field & 7) == 0) return arithmetic(test, rm, displacement(std::min(bits, 32U)), bits);
        const auto value = read(rm, bits);
        if ((field & 7) == 2) return write(rm, ~value, bits);
        if ((field & 7) == 3) {
            carry_ = value != 0;
            overflow_ = value == (Word{1} << (bits - 1));
            const auto result = (0 - value) & mask(bits);
            result_flags(result, bits);
            return write(rm, result, bits);
        }
        if ((field & 7) == 4 || (field & 7) == 5) return multiply_wide(value, bits, (field & 1) != 0);
        if ((field & 7) >= 6) return divide(value, bits, (field & 1) != 0);
        fail("unsupported F6/F7 instruction");
    }
    case 0x68: case 0x6a: return push(displacement(op == 0x68 ? 32 : 8));
    case 0xc3: return return_from_call();
    case 0xc9: regs_[rsp] = regs_[rbp]; regs_[rbp] = pop(); return;
    case 0xe8: case 0xe9: case 0xeb: {
        const auto delta = displacement(op == 0xeb ? 8 : 32);
        if (op == 0xe8) push(rip_);
        rip_ += delta;
        return;
    }
    case 0xfe: case 0xff: {
        const auto [field, rm] = decode();
        const auto group = field & 7;
        if (group <= 1) {
            const auto carry = carry_;
            arithmetic(group == 0 ? add : sub, rm, 1, op == 0xfe ? 8 : width);
            carry_ = carry;
        } else if (op == 0xfe || word_prefix) fail("unsupported indirect transfer");
        else if (group == 2 || group == 4) {
            const auto target = read(rm, 64);
            if (group == 2) push(rip_);
            rip_ = target;
        } else if (group == 6) push(read(rm, 64));
        else fail("unsupported FF instruction");
        return;
    }
    case 0x80: case 0x81: case 0x83: {
        const auto [field, rm] = decode();
        const auto value = displacement(op == 0x81 ? imm_width : 8);
        return arithmetic(field & 7, rm, value, op == 0x80 ? 8 : width);
    }
    case 0x84: case 0x85: {
        const auto [field, rm] = decode();
        const unsigned bits = op == 0x84 ? 8 : width;
        return arithmetic(test, rm, read({field}, bits), bits);
    }
    case 0x88: case 0x89: case 0x8a: case 0x8b: {
        const auto [field, rm] = decode();
        const unsigned bits = (op & 1) ? width : 8;
        if (op & 2) return write({field}, read(rm, bits), bits);
        return write(rm, read({field}, bits), bits);
    }
    case 0x8d: {
        const auto [field, rm] = decode();
        return write({field}, address(rm), width);
    }
    case 0xc6: case 0xc7: {
        const auto [field, rm] = decode();
        if ((field & 7) != 0) fail("unsupported immediate move");
        return write(rm, displacement(op == 0xc6 ? 8 : imm_width), op == 0xc6 ? 8 : width);
    }
    case 0x0f: {
        const auto second = fetch();
        if (simd(repeat ? repeat : word_prefix ? 0x66 : 0, second)) return;
        if (repeat) fail("unsupported SSE opcode " + std::to_string(second));
        if (second == 0x1f) {
            if ((decode().reg & 7) != 0) fail("invalid multi-byte nop");
            return;
        }
        if (second == 0xaf) {
            const auto [field, rm] = decode();
            return multiply({field}, regs_[field], read(rm, width), width);
        }
        if (second == 0xa3 || second == 0xab || second == 0xb3 || second == 0xbb || second == 0xba) {
            auto [field, rm] = decode();
            const auto operation = second == 0xba ? field & 7 : (second >> 3) & 7;
            if (operation < 4) fail("invalid bit test operation");
            const Word index = second == 0xba ? immediate(8) : signed_value(read({field}, width), width);
            if (rm.memory && second != 0xba) {
                // A register index into a memory bit string is signed. Round
                // down to the containing word before converting bits to bytes.
                const auto offset = std::bit_cast<std::int64_t>(index & ~Word{width - 1}) / 8;
                rm.base += static_cast<Word>(offset);
            }
            const Word bit = Word{1} << (index & (width - 1));
            const auto old = read(rm, width);
            carry_ = (old & bit) != 0;
            if (operation == 5) write(rm, old | bit, width);
            if (operation == 6) write(rm, old & ~bit, width);
            if (operation == 7) write(rm, old ^ bit, width);
            return;
        }
        if (second == 0x05) return syscall();
        if (second >= 0x80 && second <= 0x8f) {
            const auto delta = displacement(32);
            if (condition(second)) rip_ += delta;
            return;
        }
        if (second >= 0x90 && second <= 0x9f)
            return write(decode().rm, condition(second), 8);
        if (second >= 0x40 && second <= 0x4f) {
            const auto [field, rm] = decode();
            const auto value = read(rm, width);
            return write({field}, condition(second) ? value : regs_[field], width);
        }
        if (second == 0xb6 || second == 0xbe || second == 0xb7 || second == 0xbf) {
            const auto [field, rm] = decode();
            const auto bits = second & 1 ? 16U : 8U;
            const auto value = read(rm, bits);
            return write({field}, second & 8 ? signed_value(value, bits) : value, width);
        }
        fail("unsupported two-byte opcode " + std::to_string(second));
    }
    default: fail("unsupported opcode " + std::to_string(op));
    }
}

} // namespace

transmute::RunResult run_macho_x64(MachOImage image, std::span<const std::string> argv,
                                   std::span<const std::string> envp, OutputWriter output,
                                   const MachOX64Options& options) {
    if (image.architecture() != MachOArchitecture::x86_64) fail("expected an x86_64 image");
    if (image.is_bundle() || image.is_dylib()) fail("expected an executable");
    if (argv.empty()) fail("startup requires argv[0]");
    const auto base = options.load_base.value_or(image.preferred_base());
    if (!image.position_independent() && base != image.preferred_base()) fail("cannot slide a non-PIE executable");
    const auto entry = image.entry(base);
    if (base + image.image_size() > (Word{1} << 47)) fail("non-canonical user address");
    // Use the reference engine solely as a checked guest address space.
    // No instruction, callback or JIT entry point on that engine is run.
    transmute::ReferenceEngine memory(transmute::ExecutionStart{entry, image.stack_size()});
    DarwinRuntime runtime(memory, std::move(output));
    Interpreter interpreter(memory, runtime, options);
    interpreter.load(image, base);
    runtime.initialize_startup(argv, envp, argv.front());
    return interpreter.run(entry);
}

} // namespace alchemy
