#include "alchemy/macho_x64.hpp"
#include "expat_output.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {

constexpr auto intel = alchemy::MachOArchitecture::x86_64;
const std::array<std::string, 1> program{"/test"};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class F>
void rejects(F action, std::string_view diagnostic) {
    try { action(); }
    catch (const std::runtime_error& error) {
        if (std::string_view(error.what()).find(diagnostic) != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("expected rejection: " + std::string(diagnostic));
}

// A one-segment, unaligned LC_MAIN executable, including the complete
// Mach-O header. The remainder of the page is executable zero-fill,
// which must never be treated as file-backed instruction bytes.
alchemy::MachOImage image(std::initializer_list<std::uint8_t> code, unsigned protection = 5) {
    constexpr std::size_t entry = 0x101;
    std::vector<std::uint8_t> bytes(entry + code.size());
    const auto put = [&](std::size_t at, std::uint64_t value, unsigned width = 4) {
        for (unsigned i = 0; i < width; ++i) bytes.at(at + i) = static_cast<std::uint8_t>(value >> (8 * i));
    };
    put(0, 0xfeedfacf);
    put(4, 0x01000007);
    put(8, 3);
    put(12, 2);
    put(16, 2);
    put(20, 72 + 24);
    put(24, 0x200085);
    put(32, 0x19);
    put(36, 72);
    const std::string name = "__TEXT";
    std::copy(name.begin(), name.end(), bytes.begin() + 40);
    put(56, 0x100000000ULL, 8);
    put(64, 4096);
    put(80, bytes.size(), 8);
    put(88, protection);
    put(92, protection);
    put(104, 0x80000028);
    put(108, 24);
    put(112, entry);
    std::copy(code.begin(), code.end(), bytes.begin() + entry);
    return alchemy::MachOImage::parse(bytes, {}, intel);
}

void interpreter_tests() {
    const auto run = [](std::initializer_list<std::uint8_t> code) {
        return alchemy::run_macho_x64(image(code), program);
    };
    auto answer = run({0xb8, 42, 0, 0, 0, 0xc3}); // mov $42, %eax; ret
    check(answer.exit_code == 42 && answer.instructions == 2, "return and instruction count");
    check(run({0x48, 0x89, 0xe0, 0x83, 0xe0, 15, 0xc3}).exit_code == 8,
          "Darwin stack alignment at main");
    check(run({0x89, 0x7c, 0x24, 0x80, 0x8b, 0x44, 0x24, 0x80, 0xc3}).exit_code == 1,
          "argc in edi, red zone storage at -128(%rsp)");
    check(run({0x55, 0xe8, 2, 0, 0, 0, 0x5d, 0xc3, 0x8d, 0x47, 41, 0xc3}).exit_code == 42,
          "nested call, return and lea");
    check(run({0xb8, 1, 2, 3, 4, 0x66, 0xb8, 5, 6, 0xc3}).exit_code == 0x04030605,
          "16-bit immediate writes preserve high register bits");
    check(run({0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0, 0, 0, 0, 0,
               0x89, 0xf8, 0xc3}).exit_code == 1, "Clang 15-byte NOP neither accesses nor changes memory");
    check(run({0x66, 0x0f, 0x76, 0xc0, 0x0f, 0x11, 0x44, 0x24, 0xef, 0x0f, 0x57, 0xc0,
               0xf3, 0x0f, 0x6f, 0x44, 0x24, 0xef, 0x66, 0x0f, 0x7e, 0xc0, 0xc3}).exit_code == UINT32_MAX,
          "unaligned XMM store and load in the stack red zone");
    rejects([&] { (void)run({0x0f, 0x28, 0x04, 0x24, 0xc3}); }, "misaligned");
    check(run({0x66, 0x0f, 0x76, 0xc0, 0xf3, 0x0f, 0x2a, 0xcf, 0xf3, 0x0f, 0x10, 0xc1,
               0x66, 0x0f, 0x3a, 0x16, 0xc0, 3, 0xc3}).exit_code == UINT32_MAX,
          "register movss preserves the upper lanes");
    check(run({0x66, 0x0f, 0x76, 0xc0, 0xf3, 0x0f, 0x10, 0x04, 0x24,
               0x66, 0x0f, 0x3a, 0x16, 0xc0, 3, 0xc3}).exit_code == 0,
          "memory movss reads only one float and clears upper lanes");
    check(run({0x66, 0x0f, 0x76, 0xc0, 0x0f, 0x2e, 0xc0, 0x0f, 0x9a, 0xc0, 0xc3}).exit_code == 1,
          "unordered scalar floating-point comparison sets parity");
    check(run({0x0f, 0x57, 0xc0, 0x66, 0x0f, 0x3a, 0x20, 0xc7, 7,
               0x66, 0x0f, 0x3a, 0x16, 0xc0, 1, 0xc3}).exit_code == 0x01000000,
          "pinsrb selects the low byte of edi and pextrd selects a dword");
    check(run({0xb9, 32, 0, 0, 0, 0x0f, 0xa3, 0xcf, 0x0f, 0x92, 0xc0, 0xc3}).exit_code == 1,
          "register bt wraps the bit index at operand width");
    check(run({0xc7, 0x44, 0x24, 0xfc, 0, 0, 0, 0x80, 0xb9, 0xff, 0xff, 0xff, 0xff,
               0x0f, 0xa3, 0x0c, 0x24, 0x0f, 0x92, 0xc0, 0xc3}).exit_code == 1,
          "memory bt accepts a negative bit index");
    check(run({0x0f, 0xba, 0xe8, 30, 0x0f, 0xba, 0xf8, 2, 0x0f, 0xba, 0xf0, 30,
               0x83, 0xd0, 0, 0xc3}).exit_code == 5, "bts, btc and btr report the old bit in carry");
    check(run({0x66, 0xc7, 0x44, 0x24, 0xfe, 0x80, 0xff, 0x0f, 0xbf, 0x44, 0x24, 0xfe, 0xc3}).exit_code == 0xffffff80,
          "signed 16-bit guest memory load from red zone");
    check(run({0xb8, 0xff, 0xff, 0xff, 0xff, 0x48, 0x63, 0xc0, 0x48, 0xc1, 0xe8, 63, 0xc3}).exit_code == 1,
          "movsxd extends bit 31 before a logical right shift");
    check(run({0x31, 0xc0, 0x83, 0xe8, 1, 0x83, 0xd0, 0, 0x83, 0xd8, 0, 0xc3}).exit_code == UINT32_MAX,
          "adc and sbb propagate a carry across the width boundary");
    check(run({0xb8, 0, 0, 0, 0x80, 0xf7, 0xd8, 0x0f, 0x90, 0xc0, 0xc3}).exit_code == 0x80000001,
          "negation of INT_MIN sets overflow");
    check(run({0xb8, 0, 0, 0, 0x80, 0x6b, 0xc0, 0xff, 0x0f, 0x90, 0xc0, 0xc3}).exit_code == 0x80000001,
          "signed multiply of INT_MIN by -1 overflows");
    check(run({0x6b, 0xc7, 0xf9, 0x0f, 0xaf, 0xc0, 0xc1, 0xc8, 1, 0xc3}).exit_code == 0x80000018,
          "signed immediate multiply, two-operand imul and rotate");
    check(run({0xb8, 0xff, 0, 0xaa, 0xbb, 0xb1, 2, 0xf6, 0xe1, 0xc3}).exit_code == 0xbbaa01fe,
          "byte mul writes the full product to AX without changing the upper bytes");
    check(run({0x66, 0xb8, 0, 0x80, 0x66, 0xb9, 0xff, 0xff, 0x66, 0xf7, 0xe9,
               0x0f, 0x90, 0xc0, 0xc3}).exit_code == 0x8001, "word imul reports signed overflow");
    check(run({0x48, 0xc7, 0xc0, 0xff, 0xff, 0xff, 0xff, 0x48, 0xf7, 0xe0, 0x48, 0x89, 0xd0, 0xc3}).exit_code == 0xfffffffe,
          "unsigned product high half for UINT64_MAX squared");
    check(run({0x48, 0xc7, 0xc0, 0xff, 0xff, 0xff, 0xff, 0x48, 0xf7, 0xef, 0x0f, 0x90, 0xc2,
               0x48, 0x89, 0xd0, 0xc3}).exit_code == 0xffffff00, "signed product sign extension is not overflow");
    check(run({0xb8, 2, 1, 0, 0, 0xb1, 7, 0xf6, 0xf1, 0xc3}).exit_code == 0x0624,
          "byte div reads AX and writes remainder to AH");
    check(run({0xb8, 0xef, 0xff, 0, 0, 0xb1, 5, 0xf6, 0xf9, 0xc3}).exit_code == 0xfefd,
          "signed byte division truncates toward zero and keeps the dividend sign on the remainder");
    check(run({0xba, 1, 0, 0, 0, 0x66, 0xb9, 3, 0, 0x66, 0xf7, 0xf1, 0xc3}).exit_code == 0x5555,
          "word div uses the entire DX:AX dividend");
    check(run({0xb8, 17, 0, 0, 0, 0x99, 0xb9, 0xfb, 0xff, 0xff, 0xff, 0xf7, 0xf9, 0xc3}).exit_code == 0xfffffffd,
          "signed long division with negative divisor");
    check(run({0xba, 1, 0, 0, 0, 0xb9, 3, 0, 0, 0, 0x48, 0xf7, 0xf1, 0xc3}).exit_code == 0x55555555,
          "quadword div uses the entire RDX:RAX dividend");
    check(run({0x48, 0xc7, 0xc0, 0xef, 0xff, 0xff, 0xff, 0x48, 0x99, 0xb9, 5, 0, 0, 0,
               0x48, 0xf7, 0xf9, 0x89, 0xd0, 0xc3}).exit_code == 0xfffffffe, "signed quadword remainder");
    rejects([&] { (void)run({0x31, 0xc9, 0x48, 0xf7, 0xf1, 0xc3}); }, "division by zero");
    rejects([&] { (void)run({0x31, 0xc0, 0xba, 1, 0, 0, 0, 0x48, 0xf7, 0xf7, 0xc3}); }, "division overflow");
    rejects([&] { (void)run({0xb8, 0, 0, 0, 0x80, 0x99, 0xb9, 0xff, 0xff, 0xff, 0xff, 0xf7, 0xf9, 0xc3}); },
            "division overflow");
    check(run({0xb8, 0, 0, 0, 0x80, 0xb1, 33, 0xd3, 0xf8, 0xc3}).exit_code == 0xc0000000,
          "arithmetic shift uses the masked CL count");
    check(run({0xbf, 17, 0, 0, 0, 0xb8, 1, 0, 0, 2, 0x0f, 5, 0x0f, 0x0b}).exit_code == 17,
          "BSD exit must end the guest without falling through");
    std::string output;
    const auto write = image({
        0xbf, 2, 0, 0, 0,                   // mov $2, %edi
        0x48, 0x8d, 0x35, 14, 0, 0, 0,     // lea message(%rip), %rsi
        0xba, 3, 0, 0, 0,                   // mov $3, %edx
        0xb8, 4, 0, 0, 2, 0x0f, 5,         // Darwin write, syscall
        0xc3, 0x90, 'o', 'k', '\n'});
    const auto written = alchemy::run_macho_x64(write, program, {},
        [&](unsigned fd, std::span<const std::uint8_t> bytes) {
            check(fd == 2, "Darwin write descriptor");
            output.append(bytes.begin(), bytes.end());
            return alchemy::OutputResult{bytes.size(), 0};
        });
    check(written.exit_code == 3 && output == "ok\n", "Darwin write output and result");
    rejects([&] { (void)alchemy::run_macho_x64(write, program, {}, {}, {.output_limit = 2}); }, "output limit");
    check(run({0xbf, 9, 0, 0, 0, 0xb8, 4, 0, 0, 2, 0x0f, 5, 0x72, 2, 0x0f, 0x0b, 0xc3}).exit_code == 9,
          "disallowed descriptor must return Darwin EBADF with carry set");
    rejects([&] { (void)run({0xb8, 39, 0, 0, 0, 0x0f, 5, 0xc3}); }, "unsupported Darwin syscall");
    rejects([&] { (void)run({0xb8, 39, 0, 0, 2, 0x0f, 5, 0xc3}); }, "unsupported Darwin syscall");
    rejects([&] { (void)run({0x0f, 0x0b}); }, "unsupported two-byte opcode");
    rejects([&] { (void)run({0xff, 0xe4}); }, "outside executable"); // jmp *%rsp
    rejects([&] { (void)run({0xb8, 42}); }, "outside executable");
    rejects([&] { (void)run({0x31, 0xc0, 0x48, 0x89, 0x04, 0x24, 0xc3}); }, "outer return");
    rejects([&] { (void)run({0xc6, 5, 0, 0, 0, 0, 0xc3, 0xc3}); }, "write");
    rejects([&] { (void)alchemy::run_macho_x64(image({0xc3}, 7), program); }, "read-only");
    rejects([&] { (void)alchemy::run_macho_x64(image({0xeb, 0xfe}), program, {}, {},
                                               {.instruction_limit = 5}); }, "instruction limit");
}

void malformed_tls(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    const auto guest = alchemy::MachOImage::parse(bytes, {}, intel);
    rejects([&] { (void)alchemy::run_macho_x64(guest, program, {}, {}, {.tls_limit = 1}); }, "TLS storage limit");
    // Mutate isolated copies of the descriptor, preserving its chained bind.
    for (const auto& segment : guest.segments()) for (const auto& section : segment.sections) {
        if ((section.flags & 0xff) != 0x13 || section.size < 24) continue;
        const auto address = segment.file_offset + (section.address - segment.address);
        const auto run = [&] { (void)alchemy::run_macho_x64(alchemy::MachOImage::parse(bytes, {}, intel), program); };
        bytes.at(address + 8) = 1;
        rejects(run, "TLS descriptor bootstrap or key");
        bytes.at(address + 8) = 0;
        for (unsigned i = 16; i < 24; ++i) bytes.at(address + i) = 0xff;
        rejects(run, "TLS descriptor offset exceeds template");
        return;
    }
    throw std::runtime_error("missing compiled Mach-O TLS descriptors");
}

void compiled_tests(const std::filesystem::path& directory) {
    const auto run = [&](const char* name, const auto& argv, std::span<const std::string> envp,
                         std::string_view expected, std::uint32_t status, bool slide = false) {
        std::string output;
        alchemy::MachOX64Options options;
        if (slide) options.load_base = 0x180000000ULL;
        const auto result = alchemy::run_macho_x64(alchemy::MachOImage::load(directory / name, intel),
            argv, envp, [&](unsigned fd, std::span<const std::uint8_t> bytes) {
                check(fd == 1, "unexpected descriptor");
                output.append(bytes.begin(), bytes.end());
                return alchemy::OutputResult{bytes.size(), 0};
            }, options);
        if (result.exit_code != status || output != expected)
            throw std::runtime_error(std::string(name) + " returned " + std::to_string(result.exit_code) +
                                     " with output [" + output + "]");
    };
    run("hello", program, {}, "Hello World from MacOS: 27\n", 0);
    run("hello", program, {}, "Hello World from MacOS: 27\n", 0, true);
    const std::array<std::string, 3> argv{"/test", "first", "second"};
    const std::array<std::string, 1> envp{"ALCHEMY_TEST=present"};
    run("startup", argv, envp, "first\nargc 3 % second\n", 7);
    run("startup", argv, {}, "", 22);
    run("startup", program, {}, "", 21);
    run("weak_import", program, {}, "weak import null\n", 0);
    run("intel_abi", program, {}, "1 -2 3 4 5 6 /test\n", 19, true);
    run("intel_abi", argv, {}, "6 -5000000000 123456789 4294967295 A FEED -9223372036854775808\n", 37);
    const std::array<std::string, 2> memory_args{"/test", "memory"}, limited_args{"/test", "limited"};
    const std::array<std::string, 2> integer_env{"ALCHEMY_INTEGER_MORE=0", "ALCHEMY_INTEGER=  +0xface!"};
    run("intel_abi", memory_args, integer_env, "value 42 ok!\n", 0);
    // The word counter uses a global object, a function-local static, a
    // dynamically initialized thread_local object and an aligned TLS array.
    const std::array<std::string, 3> lines{"/test", "A cat hisses", "a"};
    for (bool slide : {false, true})
        run("intel_words", lines, {}, "words 4\na 3\nlines 2\nbytes 13\n", 0, slide);
    const auto with = [](const char* command) { return std::array<std::string, 2>{"/test", command}; };
    run("intel_words", program, {}, "bytes 0\n", 1);
    run("intel_words", with(" \t "), {}, "a 0\nlines 1\nbytes 3\n", 0);
    malformed_tls(directory / "intel_words");

    run("intel_lifetime", program, {}, "thread 2\nthread\nadding\nadded\nglobal\n", 0, true);
    const std::array<std::string, 1> early{"EARLY=1"};
    run("intel_lifetime", program, early, "thread\nglobal\n", 6);
    run("intel_lifetime", with("exit"), {}, "thread\nglobal\n", 7);
    run("intel_lifetime", with("immediate"), {}, "", 8);
    run("intel_lifetime", with("kernel"), {}, "", 9);
    run("intel_lifetime", with("stop"), {}, "stopping\n", 17);
    const auto lifetime = alchemy::MachOImage::load(directory / "intel_lifetime", intel);
    rejects([&] { (void)alchemy::run_macho_x64(lifetime, with("bounded"), {}, {}, {.instruction_limit = 500}); },
            "instruction limit");
    rejects([&] { (void)alchemy::run_macho_x64(lifetime, program, {}, {}, {.output_limit = 1}); }, "output limit");
    rejects([&] { run("intel_lifetime", with("unheld"), {}, "", 0); }, "unacquired static initialization guard");
    rejects([&] { run("intel_lifetime", with("recursive"), {}, "", 0); }, "recursive static initialization");
    rejects([&] { run("intel_lifetime", with("forged"), {}, "", 0); }, "unrecognized or modified TLS descriptor");
    rejects([&] { run("intel_lifetime", with("data"), {}, "", 0); }, "outside executable");
    rejects([&] { run("intel_lifetime", with("misaligned"), {}, "", 0); }, "invalid static initialization guard");
    check(alchemy::run_macho_x64(alchemy::MachOImage::load(directory / "intel_abi", intel),
              limited_args, {}, {}, {.heap_limit = 16}).exit_code == 0, "guest heap limit and Darwin ENOMEM");
    rejects([&] { run("strong_import", program, {}, "", 0); }, "_alchemy_missing_export");
    rejects([&] { run("unsupported_format", program, {}, "", 0); }, "unsupported printf conversion");
    rejects([&] { run("link_system.dylib", program, {}, "", 0); }, "expected an executable");
}

void expat_test(const std::filesystem::path& executable, const std::filesystem::path& runtime) {
    const auto load = [&] { return alchemy::MachOImage::load(executable, intel); };
    rejects([&] { (void)alchemy::run_macho_x64(load(), program); }, "libexpat.1.dylib");
    alchemy::MachOX64Options options;
    options.runtime_directories.push_back(runtime);
    for (const auto base : {0x100000000ULL, 0x180000000ULL}) {
        options.load_base = base;
        std::string output;
        const auto result = alchemy::run_macho_x64(load(), program, {},
            [&](unsigned fd, std::span<const std::uint8_t> bytes) {
                check(fd == 1, "unexpected XML parser diagnostic");
                output.append(bytes.begin(), bytes.end());
                return alchemy::OutputResult{bytes.size(), 0};
            }, options);
        check(result.exit_code == 0 && output == expat_fixture::expected,
              "Intel libexpat callbacks, namespaces, custom encoding or error reporting");
    }

    // Stage a private copy. Never mutate the installed guest runtime.
    struct Scratch {
        std::filesystem::path path;
        explicit Scratch(const std::filesystem::path& parent) {
            for (unsigned i = 0; i < 128; ++i) {
                path = parent / ("unverified-expat-" + std::to_string(i));
                if (std::filesystem::create_directory(path)) return;
            }
            throw std::runtime_error("cannot create private Expat test directory");
        }
        ~Scratch() {
            std::error_code ignored;
            std::filesystem::remove(path / "libexpat.1.dylib", ignored);
            std::filesystem::remove(path / "provenance.json", ignored);
            std::filesystem::remove(path, ignored);
        }
    } scratch(executable.parent_path());
    const auto staged = scratch.path / "libexpat.1.dylib";
    std::filesystem::copy_file(runtime / "libexpat.1.dylib", staged);
    options.runtime_directories = {scratch.path, runtime};
    const auto try_load = [&] { (void)alchemy::run_macho_x64(load(), program, {}, {}, options); };
    rejects(try_load, "missing provenance.json");
    std::filesystem::copy_file(runtime / "provenance.json", scratch.path / "provenance.json");
    check(std::ofstream(staged, std::ios::binary | std::ios::app).put('!').good(), "cannot change staged Expat copy");
    rejects(try_load, "SHA-256 differs from provenance.json");
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 1) interpreter_tests();
        else if (argc == 2) compiled_tests(argv[1]);
        else if (argc == 3) expat_test(argv[1], argv[2]);
        else throw std::runtime_error("expected an optional Intel fixture directory");
        std::cout << "Alchemy Intel Mach-O tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
