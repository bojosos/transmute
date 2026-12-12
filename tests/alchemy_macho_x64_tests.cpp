#include "alchemy/macho_x64.hpp"

#include <algorithm>
#include <array>
#include <iostream>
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
    rejects([&] { run("strong_import", program, {}, "", 0); }, "_alchemy_missing_export");
    rejects([&] { run("unsupported_format", program, {}, "", 0); }, "unsupported printf conversion");
    rejects([&] { run("link_system.dylib", program, {}, "", 0); }, "expected an executable");
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 1) interpreter_tests();
        else if (argc == 2) compiled_tests(argv[1]);
        else throw std::runtime_error("expected an optional Intel fixture directory");
        std::cout << "Alchemy Intel Mach-O tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
