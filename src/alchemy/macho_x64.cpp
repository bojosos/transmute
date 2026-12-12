#include "alchemy/macho_x64.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <sstream>
#include <stdexcept>
#include <utility>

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
constexpr std::array<std::string_view, 10> imports{
    "_strlen", "_strnlen", "_strcmp", "_strncmp", "_strchr", "_memcpy", "_memmove", "_memset", "_memcmp", "_exit"};
constexpr std::size_t maximum = 1024 * 1024;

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
          limit_(options.instruction_limit), output_left_(options.output_limit) {}

    void load(MachOImage& image, Word base) {
        if (!image.dyld_environment().empty()) fail("unsupported LC_DYLD_ENVIRONMENT");
        for (const auto& dependency : image.dependencies()) {
            if (dependency.install_name != libsystem || dependency.reexport)
                fail("unsupported dependency " + dependency.install_name);
        }
        for (const auto& segment : image.segments()) {
            for (const auto& section : segment.sections) {
                const auto type = section.flags & 0xff;
                if (type == 0xa || (type >= 0x11 && type <= 0x15))
                    fail("unsupported finalizer or thread-local section " + section.name);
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
        image.bind(memory_, base, [&](std::int32_t ordinal, std::string_view symbol, bool)
                   -> std::optional<Word> {
            if (ordinal <= 0 || static_cast<std::size_t>(ordinal) > image.dependencies().size())
                fail("unsupported import ordinal for " + std::string(symbol));
            for (std::size_t i = 0; i < imports.size(); ++i) {
                if (symbol == imports[i]) {
                    bound_[i] = true;
                    return import_base + i;
                }
            }
            const auto address = runtime_.resolve(libsystem, symbol);
            if (symbol == "_puts") puts_ = address;
            else if (symbol == "_printf") printf_ = address;
            else return std::nullopt;
            return address;
        });
        image.protect(memory_, base);
    }

    transmute::RunResult run(Word entry, std::span<const Word> initializers) {
        require_code(entry);
        for (const auto address : initializers) require_code(address);
        for (const auto address : initializers) {
            call(address);
            if (exit_) return {*exit_, steps_};
        }
        call(entry);
        return {exit_.value_or(static_cast<std::uint32_t>(regs_[rax])), steps_};
    }

private:
    struct Range { Word start, size; };
    transmute::GuestMemory& memory_;
    const transmute::CpuState& startup_;
    DarwinRuntime& runtime_;
    Word limit_, output_left_, steps_{}, rip_{}, instruction_{}, main_sp_{};
    std::array<Word, 16> regs_{};
    std::vector<Range> code_;
    std::optional<Word> puts_, printf_;
    std::array<bool, imports.size()> bound_{};
    std::optional<std::uint32_t> exit_;
    bool returned_{}, zero_{}, carry_{}, sign_{}, overflow_{}, parity_{};
    unsigned rex_{};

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

    void call(Word entry) {
        // DarwinRuntime has already constructed argv, envp and apple in
        // guest memory. A SysV call pushes an eight-byte return address
        // below the aligned stack, leaving the 128-byte red zone free.
        regs_.fill(0);
        for (unsigned i = 0; i < 4; ++i) regs_[integer_args[i]] = startup_.x[i];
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
                } else if (rip_ == printf_ || rip_ == puts_) {
                    print(rip_ == puts_);
                    return_from_call();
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

    Word library_call(std::string_view name) {
        const auto a = argument(0), b = argument(1), n = argument(2);
        if (name == "_exit") {
            exit_ = static_cast<std::uint32_t>(a);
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

    void print(bool puts) {
        if ((regs_[rsp] & 15) != 8) fail("misaligned libSystem call stack");
        if (!puts && (regs_[rax] & 255) != 0) fail("unsupported vector arguments to printf");
        const auto string = [&](Word address) {
            bool terminated = false;
            const auto bytes = memory_.read_string(address, 1, maximum, &terminated);
            if (!terminated) fail("unterminated or excessive guest string");
            return std::string(bytes.begin(), bytes.end());
        };
        auto format = string(argument(0));
        std::string text;
        if (puts) {
            text = std::move(format);
            text += '\n';
        } else {
            std::size_t next = 1;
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
        if (text.size() > output_left_) fail("output limit exceeded");
        const auto writer = runtime_.output_writer();
        std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
        while (!bytes.empty()) {
            const auto result = writer(1, bytes);
            if (result.bytes_written > bytes.size()) fail("invalid output byte count");
            output_left_ -= result.bytes_written;
            if (!result.bytes_written || result.error) {
                regs_[rax] = UINT32_MAX;
                return;
            }
            bytes = bytes.subspan(result.bytes_written);
        }
        regs_[rax] = text.size();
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

    void step();
};

void Interpreter::step() {
    auto op = fetch();
    // Clang's alignment padding includes 66-prefixed multi-byte NOPs.
    const bool word_prefix = op == 0x66;
    while (op == 0x66) op = fetch();
    rex_ = 0;
    if ((op & 0xf0) == 0x40) {
        rex_ = op;
        op = fetch();
    }
    const unsigned width = (rex_ & 8) ? 64 : word_prefix ? 16 : 32;
    const unsigned imm_width = std::min(width, 32U);
    const unsigned reg = (op & 7) | ((rex_ & 1) << 3);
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
        fail("unsupported multiply or division instruction");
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
        if (second == 0x1f) {
            if ((decode().reg & 7) != 0) fail("invalid multi-byte nop");
            return;
        }
        if (second == 0xaf) {
            const auto [field, rm] = decode();
            return multiply({field}, regs_[field], read(rm, width), width);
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
    return interpreter.run(entry, image.initializers(memory, base));
}

} // namespace alchemy
