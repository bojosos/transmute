#include "alchemy/module_loader.hpp"
#include "alchemy/darwin_version.hpp"
#include "alchemy/process.hpp"
#include "alchemy/runtime_libraries.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr std::uint64_t preferred = 0x100000000ULL;
// The full suite uses the reference engine, whose optional x64 JIT is
// Windows-only. The registration check also runs in its own FX process.
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
constexpr bool reference_jit = true;
#else
constexpr bool reference_jit = false;
#endif

void expect(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void fails(const std::function<void()>& operation, std::string_view expected) {
    try { operation(); }
    catch (const std::runtime_error& error) {
        expect(std::string_view(error.what()).find(expected) != std::string_view::npos, "wrong rejection diagnostic");
        return;
    }
    throw std::runtime_error("malformed loader input was accepted");
}

void put32(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint32_t value) {
    for (unsigned index = 0; index < 4; ++index) bytes.at(at + index) = static_cast<std::uint8_t>(value >> (index * 8));
}
void put64(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint64_t value) {
    put32(bytes, at, static_cast<std::uint32_t>(value));
    put32(bytes, at + 4, static_cast<std::uint32_t>(value >> 32));
}
std::uint32_t get32(const std::vector<std::uint8_t>& bytes, std::size_t at) {
    std::uint32_t value = 0;
    for (unsigned index = 0; index < 4; ++index) value |= static_cast<std::uint32_t>(bytes.at(at + index)) << (index * 8);
    return value;
}
void text(std::vector<std::uint8_t>& bytes, std::size_t at, std::string_view value) {
    for (const auto byte : value) bytes.at(at++) = static_cast<std::uint8_t>(byte);
    bytes.at(at) = 0;
}
std::size_t command(std::vector<std::uint8_t>& bytes, std::uint32_t kind, std::uint32_t size) {
    const auto at = static_cast<std::size_t>(32 + get32(bytes, 20));
    expect(at + size < 0x500, "test load commands overlap code");
    put32(bytes, at, kind); put32(bytes, at + 4, size);
    put32(bytes, 16, get32(bytes, 16) + 1);
    put32(bytes, 20, get32(bytes, 20) + size);
    return at;
}
std::vector<std::uint8_t> image(std::uint32_t type = 2, bool tls = false, std::string_view identity = "@loader_path/unit.dylib") {
    std::vector<std::uint8_t> bytes(0x3000);
    put32(bytes, 0, 0xfeedfacf); put32(bytes, 4, 0x0100000c);
    put32(bytes, 12, type); put32(bytes, 24, 0x85);
    for (unsigned index = 0; index < 3; ++index) {
        const auto count = tls && index == 1 ? 2U : 0U;
        const auto at = command(bytes, 0x19, 72 + count * 80);
        text(bytes, at + 8, index == 0 ? "__TEXT" : index == 1 ? "__DATA" : "__LINKEDIT");
        put64(bytes, at + 24, preferred + index * 0x1000ULL);
        put64(bytes, at + 32, 0x1000); put64(bytes, at + 40, index * 0x1000ULL);
        put64(bytes, at + 48, 0x1000);
        put32(bytes, at + 56, index == 0 ? 5 : index == 1 ? 3 : 1);
        put32(bytes, at + 60, index == 0 ? 5 : index == 1 ? 3 : 1);
        put32(bytes, at + 64, count);
        for (unsigned section = 0; section < count; ++section) {
            const auto pos = at + 72 + section * 80;
            text(bytes, pos, section == 0 ? "__thread_data" : "__thread_vars");
            text(bytes, pos + 16, "__DATA");
            put64(bytes, pos + 32, preferred + 0x1000 + section * 16);
            put64(bytes, pos + 40, section == 0 ? 16 : 24);
            put32(bytes, pos + 48, 0x1000 + section * 16);
            put32(bytes, pos + 52, 3); put32(bytes, pos + 64, section == 0 ? 0x11 : 0x13);
        }
    }
    if (type == 2) { const auto at = command(bytes, 0x80000028, 24); put64(bytes, at + 8, 0x500); }
    if (type == 6) {
        const auto at = command(bytes, 0xd, std::max<std::uint32_t>(56, static_cast<std::uint32_t>((24 + identity.size() + 1 + 7) & ~7ULL)));
        put32(bytes, at + 8, 24);
        text(bytes, at + 24, identity);
    }
    put32(bytes, 0x500, 0x528000e0); // mov w0, #7
    put32(bytes, 0x504, 0xd65f03c0); // ret
    return bytes;
}

void dependency(std::vector<std::uint8_t>& bytes, std::string_view name, bool reexport = false) {
    const auto size = static_cast<std::uint32_t>((24 + name.size() + 1 + 7) & ~7ULL);
    const auto at = command(bytes, reexport ? 0x8000001fU : 0xcU, size);
    put32(bytes, at + 8, 24); text(bytes, at + 24, name);
}

void uleb(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
    do { const auto byte = static_cast<std::uint8_t>(value & 0x7fU); value >>= 7; bytes.push_back(static_cast<std::uint8_t>(byte | (value ? 0x80U : 0))); } while (value);
}

void exports(std::vector<std::uint8_t>& bytes, std::string_view name, unsigned flags,
             std::uint64_t value, std::string_view imported = {}) {
    std::vector<std::uint8_t> terminal;
    uleb(terminal, flags); uleb(terminal, value);
    if ((flags & 8U) != 0) { for (const auto byte : imported) terminal.push_back(static_cast<std::uint8_t>(byte)); terminal.push_back(0); }
    std::vector<std::uint8_t> trie{0, 1};
    for (const auto byte : name) trie.push_back(static_cast<std::uint8_t>(byte));
    trie.push_back(0); trie.push_back(static_cast<std::uint8_t>(trie.size() + 1));
    uleb(trie, terminal.size()); trie.insert(trie.end(), terminal.begin(), terminal.end()); trie.push_back(0);
    for (std::size_t offset = 0; offset < trie.size(); ++offset) bytes.at(0x2300 + offset) = trie[offset];
    const auto at = command(bytes, 0x80000033, 16); put32(bytes, at + 8, 0x2300); put32(bytes, at + 12, static_cast<std::uint32_t>(trie.size()));
}

std::size_t classic(std::vector<std::uint8_t>& bytes, const std::array<std::vector<std::uint8_t>, 4>& streams) {
    const auto at = command(bytes, 0x80000022, 48);
    for (unsigned index = 0; index < 4; ++index) {
        const auto offset = 0x2000 + index * 0x80;
        put32(bytes, at + 8 + index * 8, offset);
        put32(bytes, at + 12 + index * 8, static_cast<std::uint32_t>(streams[index].size()));
        for (std::size_t pos = 0; pos < streams[index].size(); ++pos) bytes.at(offset + pos) = streams[index][pos];
    }
    return at;
}

void parser_tests() {
    auto bytes = image(); dependency(bytes, "/usr/lib/libSystem.B.dylib");
    put64(bytes, 0x1000, preferred + 0x500);
    std::vector<std::uint8_t> bind{0x11, 0x40, '_', 'p', 'u', 't', 's', 0, 0x71, 8, 0x60, 0x7f, 0x90, 0};
    classic(bytes, {{{0x11, 0x21, 0, 0x51, 0}, bind, {}, {}}});
    auto parsed = alchemy::MachOImage::parse(bytes);
    transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
    parsed.map(engine, preferred);
    parsed.bind(engine, preferred, [](auto ordinal, auto name, auto) -> std::optional<std::uint64_t> {
        expect(ordinal == 1 && name == "_puts", "wrong classic binding symbol"); return 0x500000001ULL;
    });
    expect(engine.read64(preferred + 0x1000) == preferred + 0x500, "classic rebasing failed");
    expect(engine.read64(preferred + 0x1008) == 0x500000000ULL, "classic signed binding addend failed");
    // Two ascending rebases followed by a backward step into the gap.
    // Repeats must still be rejected in both parts of the stream.
    for (const auto last : std::array<std::uint8_t, 4>{0, 8, 16, 24}) {
        auto scattered = image();
        for (unsigned offset = 0; offset < 32; offset += 8)
            put64(scattered, 0x1000 + offset, preferred + 0x500);
        classic(scattered, {{{0x11, 0x21, 0, 0x51, 0x21, 16, 0x51, 0x21, 8, 0x51, 0x21, last, 0x51, 0}, {}, {}, {}}});
        if (last == 24)
            expect(alchemy::MachOImage::parse(scattered).fixup_count() == 4, "out-of-order rebases");
        else
            fails([&] { (void)alchemy::MachOImage::parse(scattered); }, "repeated classic rebase");
    }
    // A classic rebase may point one past a segment's end (Go's runtime.end); one byte further, or anywhere below
    // the image base (the __PAGEZERO range), is still refused.
    const auto rebased_to = [&](std::uint64_t target) { auto copy = bytes; put64(copy, 0x1000, target); return copy; };
    auto image_end = alchemy::MachOImage::parse(rebased_to(preferred + 0x3000));
    transmute::ReferenceEngine end_engine(transmute::ExecutionStart{preferred + 0x500});
    image_end.map(end_engine, preferred);
    image_end.bind(end_engine, preferred, [](auto, auto, auto) -> std::optional<std::uint64_t> { return 0x500000001ULL; });
    expect(end_engine.read64(preferred + 0x1000) == preferred + 0x3000, "one-past-the-end classic rebase failed");
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(rebased_to(preferred + 0x3001))); }, "classic rebase target outside");
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(rebased_to(0x1000))); }, "classic rebase target outside");
    auto invalid_ordinal = bytes; invalid_ordinal[0x2080] = 0x12;
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(invalid_ordinal)); }, "ordinal");
    auto truncated = bytes; put32(truncated, 32 + get32(truncated, 20) - 48 + 12, 2);
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(truncated)); }, "truncated");
    auto threaded = bytes; threaded[0x2080] = 0xd0;
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(threaded)); }, "threaded");

    auto weak = image(); classic(weak, {{{}, {}, {0x40, '_', 'x', 0, 0x71, 0, 0x90, 0}, {}}});
    parsed = alchemy::MachOImage::parse(weak);
    expect(parsed.imports().size() == 1 && parsed.imports()[0].library_ordinal == -3 && parsed.imports()[0].weak,
           "weak lookup stream lost semantics");
    auto lazy = image(); dependency(lazy, "/usr/lib/libSystem.B.dylib");
    classic(lazy, {{{}, {}, {}, {0x11, 0x40, '_', 'x', 0, 0x71, 0, 0x90, 0, 0x11, 0x40, '_', 'y', 0, 0x71, 8, 0x90, 0}}});
    expect(alchemy::MachOImage::parse(lazy).imports().size() == 2, "lazy entries were not parsed eagerly");
    // A lazy pointer is first rebased to its helper and subsequently bound.
    auto lazy_rebase = image(); dependency(lazy_rebase, "/usr/lib/libSystem.B.dylib");
    put64(lazy_rebase, 0x1000, preferred + 0x500);
    classic(lazy_rebase, {{{0x11, 0x21, 0, 0x51}, {}, {}, {0x11, 0x40, '_', 'x', 0, 0x71, 0, 0x90, 0}}});
    expect(alchemy::MachOImage::parse(lazy_rebase).imports().size() == 1, "lazy rebase was not replaced by eager binding");
    // Apple's linker emits a backwards step using unsigned ULEB128 wrapping.
    auto backwards = image(); dependency(backwards, "/usr/lib/libSystem.B.dylib");
    std::vector<std::uint8_t> backwards_bind{0x11, 0x40, '_', 'x', 0, 0x71, 16, 0x90, 0x80};
    uleb(backwards_bind, UINT64_MAX - 23); backwards_bind.push_back(0x90); backwards_bind.push_back(0);
    classic(backwards, {{{}, backwards_bind, {}, {}}});
    expect(alchemy::MachOImage::parse(backwards).imports().size() == 2, "checked backwards bind step failed");
    auto underflow = backwards; underflow.at(0x2080 + 9) = 0xe7;
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(underflow)); }, "underflows");
    auto duplicated = image(); dependency(duplicated, "/usr/lib/libSystem.B.dylib");
    const std::vector<std::uint8_t> same_binding{0x11, 0x40, '_', 'x', 0, 0x71, 0, 0x90,
        0x71, 0, 0x90, 0};
    classic(duplicated, {{{}, same_binding, {}, {}}});
    expect(alchemy::MachOImage::parse(duplicated).imports().size() == 2, "identical bind records rejected");
    auto conflicting = duplicated;
    const std::vector<std::uint8_t> conflict_binding{0x11, 0x40, '_', 'x', 0, 0x71, 0, 0x90,
        0x40, '_', 'y', 0, 0x71, 0, 0x90, 0};
    put32(conflicting, 32 + get32(conflicting, 20) - 48 + 20, static_cast<std::uint32_t>(conflict_binding.size()));
    for (std::size_t index = 0; index < conflict_binding.size(); ++index) conflicting[0x2080 + index] = conflict_binding[index];
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(conflicting)); }, "conflicting classic");
    auto coalesced = image(8); dependency(coalesced, "/usr/lib/libSystem.B.dylib");
    classic(coalesced, {{{}, {0x11, 0x40, '_', 'x', 0, 0x71, 0, 0x90, 0},
        {0x40, '_', 'x', 0, 0x71, 0, 0x90, 0}, {0x11, 0x40, '_', 'x', 0, 0x71, 0, 0x90, 0}}});
    auto coalesced_image = alchemy::MachOImage::parse(coalesced);
    constexpr auto coalesced_base = 0x180000000ULL;
    coalesced_image.map(engine, coalesced_base);
    coalesced_image.bind(engine, coalesced_base, [](auto ordinal, auto, auto) -> std::optional<std::uint64_t> {
        return ordinal == -3 ? 0x500000020ULL : 0x500000010ULL;
    });
    expect(engine.read64(coalesced_base + 0x1000) == 0x500000020ULL, "lazy binding overwrote weak coalescing");

    auto bundle = image(8); exports(bundle, "_answer", 4, 0x500);
    parsed = alchemy::MachOImage::parse(bundle);
    expect(parsed.is_bundle() && parsed.exports()[0].weak_definition, "bundle weak export missing");
    fails([&] { static_cast<void>(parsed.entry(preferred)); }, "entry");
    auto absolute = image(8); exports(absolute, "_constant", 2, 27);
    expect(alchemy::MachOImage::parse(absolute).exported_symbol("_constant", preferred) == 27, "absolute export slid");
    auto renamed = image(8); dependency(renamed, "@rpath/other.dylib", true); exports(renamed, "_alias", 8, 1, "_answer");
    parsed = alchemy::MachOImage::parse(renamed);
    expect(parsed.dependencies()[0].reexport && parsed.exports()[0].imported_name == "_answer", "renamed reexport missing");
    auto repeated_identity = image(8);
    dependency(repeated_identity, "@rpath/first.dylib");
    dependency(repeated_identity, "@rpath/first.dylib", true);
    dependency(repeated_identity, "@rpath/second.dylib");
    classic(repeated_identity, {{{}, {0x12, 0x40, '_', 'x', 0, 0x71, 0, 0x90, 0}, {}, {}}});
    const auto repeated_image = alchemy::MachOImage::parse(repeated_identity);
    expect(repeated_image.dependencies().size() == 2 && repeated_image.dependencies()[0].reexport &&
           repeated_image.dependencies()[1].install_name == "@rpath/second.dylib" &&
           repeated_image.imports()[0].library_ordinal == 2, "reexport identity changed following library ordinals");
    struct ChainedCase { unsigned format; unsigned inline_addend; std::uint64_t import_addend; std::uint64_t expected; };
    for (const auto scenario : {ChainedCase{1, 128, 0, 1128}, ChainedCase{1, 255, 0, 1255},
                               ChainedCase{3, 0, 1ULL << 63, (1ULL << 63) + 1000},
                               ChainedCase{3, 0, UINT64_MAX - 6, 993}}) {
        auto chained = image(8); dependency(chained, "/usr/lib/libSystem.B.dylib");
        const auto at = command(chained, 0x80000034, 16);
        constexpr std::size_t payload = 0x2400;
        put32(chained, at + 8, payload); put32(chained, at + 12, 128);
        put32(chained, payload + 4, 28); put32(chained, payload + 8, 96);
        const auto symbols = scenario.format == 3 ? 112U : 100U;
        put32(chained, payload + 12, symbols); put32(chained, payload + 16, 1);
        put32(chained, payload + 20, scenario.format); put32(chained, payload + 28, 3);
        put32(chained, payload + 36, 16); put32(chained, payload + 44, 24);
        chained[payload + 48] = 0; chained[payload + 49] = 16; // 4096-byte page.
        chained[payload + 50] = 6;
        put64(chained, payload + 52, 0x1000); chained[payload + 64] = 1;
        put32(chained, payload + 96, 1); text(chained, payload + symbols, "_x");
        if (scenario.format == 3) put64(chained, payload + 104, scenario.import_addend);
        put64(chained, 0x1000, (1ULL << 63) | (static_cast<std::uint64_t>(scenario.inline_addend) << 24));
        const auto chained_image = alchemy::MachOImage::parse(chained);
        constexpr auto chained_base = 0x1c0000000ULL;
        transmute::ReferenceEngine chained_engine(transmute::ExecutionStart{chained_base + 0x500});
        chained_image.map(chained_engine, chained_base);
        chained_image.bind(chained_engine, chained_base, [](auto, auto, auto) -> std::optional<std::uint64_t> { return 1000; });
        expect(chained_engine.read64(chained_base + 0x1000) == scenario.expected,
               "chained addend lost its unsigned pointer-value representation");
    }
    auto tls = image(8, true); exports(tls, "_tls", 1, 0x1010);
    expect(alchemy::MachOImage::parse(tls).exports()[0].thread_local_descriptor, "TLS export missing");
    put64(tls, 104 + 72 + 80 + 40, 8);
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(tls)); }, "misaligned TLS");

    std::vector<std::uint8_t> fat(0x4000);
    const auto big32 = [&](std::size_t at, std::uint32_t value) {
        for (unsigned index = 0; index < 4; ++index) fat.at(at + index) = static_cast<std::uint8_t>(value >> ((3 - index) * 8));
    };
    big32(0, 0xcafebabe); big32(4, 1); big32(8, 0x0100000c);
    big32(16, 0x1000); big32(20, static_cast<std::uint32_t>(bundle.size())); big32(24, 12);
    std::copy(bundle.begin(), bundle.end(), fat.begin() + 0x1000);
    expect(alchemy::MachOImage::parse(fat).is_bundle(), "universal ARM64 slice not selected");
    big32(16, 0xfffff000);
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(fat)); }, "out-of-range");
    big32(0, 0xcafebabf); big32(16, 0); big32(20, 0x1000);
    big32(24, 0); big32(28, static_cast<std::uint32_t>(bundle.size())); big32(32, 12); big32(36, 0);
    expect(alchemy::MachOImage::parse(fat).is_bundle(), "64-bit universal ARM64 slice not selected");
    big32(4, 2); big32(40, 0x0100000c); big32(44, 0); big32(48, 0); big32(52, 0x1000);
    big32(56, 0); big32(60, static_cast<std::uint32_t>(bundle.size())); big32(64, 12); big32(68, 0);
    fails([&] { static_cast<void>(alchemy::MachOImage::parse(fat)); }, "overlapping");
}

struct LoaderFiles {
    const std::filesystem::path directory = std::filesystem::temp_directory_path() /
        ("alchemy-loader-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    LoaderFiles() { expect(std::filesystem::create_directory(directory), "cannot create loader test directory"); }
    ~LoaderFiles() { std::error_code error; std::filesystem::remove_all(directory, error); }
    std::filesystem::path write(std::string_view name, const std::vector<std::uint8_t>& bytes) const {
        const auto path = directory / name;
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        expect(static_cast<bool>(output), "cannot write authored test image"); return path;
    }
};

void provider_image_tests(transmute::ReferenceEngine& engine, alchemy::ProcessContext& context, alchemy::ModuleLoader& loader);

void bundle_lifetime_tests(const LoaderFiles& files, transmute::ReferenceEngine& engine,
                           alchemy::ProcessContext& context, alchemy::ModuleLoader& loader) {
    auto plugin = image(8);
    exports(plugin, "_answer", 0, 0x500);
    const auto path = files.write("retire.bundle", plugin).string();
    const auto initial = context.images().size();
    const auto first = loader.open(path, 2 | 4);
    const auto alias = loader.open(path, 2 | 4 | 0x100); // RTLD_FIRST
    const auto answer = loader.symbol(first, "answer");
    const auto header = context.images().back().begin;
    expect(first != alias && answer && answer->address == header + 0x500 &&
           engine.invoke_callback(answer->address, std::span<const std::uint64_t>{}) == 7,
           "missing bundle code before unload");
    const auto reg = context.resolve("/usr/lib/libSystem.B.dylib", "__dyld_register_func_for_remove_image");
    expect(reg.has_value(), "no dyld remove-image callback registration");
    std::vector<std::uint64_t> events;
    const auto destructor = context.install_function("_test_destructor", [&](auto& state, auto&) {
        events.push_back(state.x[0]);
    });
    const auto removed = context.install_function("_test_remove", [&](auto& state, auto&) {
        const auto address = state.x[0];
        expect(state.x[1] == address - preferred && engine.query_region(address) &&
               context.images().back().header == address, "remove callback ran after image retirement");
        events.push_back(address);
        fails([&] { static_cast<void>(loader.open(path, 2)); }, "being unloaded");
        expect(!loader.close(alias), "remove callback recursively consumed a handle");
    });
    static_cast<void>(engine.invoke_callback(reg->address, std::array<std::uint64_t, 1>{removed}));
    context.register_finalizer(destructor, 1, preferred + 16);
    context.register_finalizer(destructor, 2, header + 32);
    context.register_finalizer(destructor, 3, header);
    expect(loader.close(first) && events.empty() && engine.query_region(header), "unloaded through a live alias");
    expect(loader.close(alias) && events == std::vector<std::uint64_t>{3, 2, header} &&
           context.images().size() == initial && !engine.query_region(header) &&
           !engine.query_region(header + 0x1000) && !engine.query_region(header + 0x2000),
           "last close did not finalize and unmap just the bundle");
    expect(!loader.close(alias), "retired bundle handle accepted");
    fails([&] { static_cast<void>(loader.open(path, 2 | 0x10)); }, "RTLD_NOLOAD");
    const auto reopened = loader.open(path, 2 | 4);
    const auto second = context.images().back().begin;
    expect(reopened != first && second != header && !loader.close(first), "stale handle or address was reused");
    // Both a direct return and an older stack frame must keep code alive.
    expect(loader.close(reopened, second + 0x500) && engine.query_region(second), "direct self-unload");
    const auto frame = context.allocate_guest(16, 16);
    engine.write64(frame, 0);
    engine.write64(frame + 8, second + 0x504);
    expect(loader.close(loader.open(path, 2 | 0x10), preferred + 0x500, frame) &&
           engine.query_region(second), "indirect self-unload");
    context.darwin_references_image = [second](auto begin, auto end) { return begin <= second && second < end; };
    expect(loader.close(loader.open(path, 2 | 0x10)) && engine.query_region(second), "live callback did not pin code");
    context.darwin_references_image = {};
    expect(loader.close(loader.open(path, 2 | 0x10)) && !engine.query_region(second), "unpinned bundle stayed resident");
    context.run_finalizers();
    expect(events == std::vector<std::uint64_t>{3, 2, header, second, 1}, "wrong DSO or duplicate close notifications");
}

void registration_order_tests() {
    const LoaderFiles files;
    transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
    alchemy::ProcessContext context(engine, [](unsigned, std::span<const std::uint8_t> bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
    context.working_directory = files.directory;
    alchemy::ModuleLoader loader(context, files.write("main", image()));
    static_cast<void>(loader.load_main());
    loader.initialize({});

    // At the instant a category becomes visible, a running thread can jump
    // directly to its IMP. Exercise this window without relying on scheduling.
    std::uint64_t base{};
    const auto verify = [&](bool registering) {
        const auto code = engine.query_region(base + 0x500);
        const auto data = engine.query_region(base + 0x1000);
        expect(code && code->readable && code->executable && !code->writable, "bundle code was not RX at registration");
        expect(data && data->readable && !data->executable && data->writable == registering,
               "bundle constants must be writable only for registration fixups");
    };
    context.prepare_images = [&](std::span<const alchemy::ImageRuntimeInfo> images) {
        expect(images.size() == 1 && !base, "unexpected bundle registration");
        base = images.front().begin;
        verify(true);
        engine.write64(base + 0x1000, base + 0x500);
        expect(engine.invoke_callback(engine.read64(base + 0x1000), std::span<const std::uint64_t>{}) == 7,
               "bundle code was not callable during registration");
    };

    // Reuse the two-section data layout for an invalid terminator list.
    // A mapped data pointer must be rejected before the runtime sees the image.
    constexpr auto data_segment = 32 + 72;
    auto invalid = image(8, true);
    constexpr auto section = data_segment + 72;
    text(invalid, section, "__mod_term_func");
    put32(invalid, section + 64, 0xa);
    put32(invalid, section + 80 + 64, 0);
    put64(invalid, 0x1000, preferred + 0x1000);
    const auto rejected = files.write("invalid.bundle", invalid);
    fails([&] { static_cast<void>(loader.open(rejected.string(), 2)); }, "module finalizer is not executable");
    expect(!base && context.images().size() == 1, "invalid bundle was exposed to the runtime");

    auto plugin = image(8);
    put32(plugin, data_segment + 68, 0x10); // SG_READ_ONLY
    const auto source = files.write("category.bundle", plugin);
    static_cast<void>(loader.open(source.string(), 2));
    expect(base && context.images().back().begin == base, "registered bundle was not published");
    verify(false);
    expect(engine.read64(base + 0x1000) == base + 0x500, "registration fixup was lost");
    context.prepare_images = {};
    provider_image_tests(engine, context, loader);
    bundle_lifetime_tests(files, engine, context, loader);
}

void provider_image_tests(transmute::ReferenceEngine& engine, alchemy::ProcessContext& context, alchemy::ModuleLoader& loader) {
    const auto images = context.images();
    const auto main_header = images.front().header;
    constexpr auto system = "/usr/lib/libSystem.B.dylib";
    constexpr auto objc = "/usr/lib/libobjc.A.dylib";
    const auto image_at = context.resolve(system, "_dyld_image_header_containing_address");
    const auto from_handle = context.resolve(system, "__dyld_get_dlopen_image_header");
    expect(image_at && from_handle, "missing provider dyld queries");
    const auto lookup = [&](std::uint64_t address) {
        return engine.invoke_callback(image_at->address, std::array<std::uint64_t, 1>{address});
    };
    const auto data = context.allocate_guest(64);
    expect(!lookup(data) && !context.provider_image(objc), "unregistered provider was materialized");
    const auto publish = [&](const char* name, std::uint64_t address) {
        context.install_export(objc, name, {address, alchemy::ExportKind::data});
    };
    publish("_counter", data);
    publish("__counter", data);
    const auto callback = context.install_function("_increment", [](auto&, auto&) {}, objc);
    const auto header = lookup(data);
    expect(header && header != main_header && lookup(callback) == header && lookup(header + 16) == header &&
           !lookup(data + 1) && !lookup(data + 8), "provider lookup confused an export with adjacent storage");
    const auto region = engine.query_region(header);
    expect(region && region->readable && !region->writable && !region->executable, "provider metadata must be read-only");
    expect(engine.read32(header) == 0xfeedfacf && engine.read32(header + 4) == 0x0100000c &&
           engine.read32(header + 12) == 6 && engine.read32(header + 16) == 3 &&
           engine.read32(header + 32) == 0x19 && engine.read64(header + 56) == header &&
           engine.read32(header + 104) == 0x32 && engine.read32(header + 112) == 1 &&
           engine.read32(header + 116) == alchemy::macos_packed_version && !engine.read32(header + 120) &&
           engine.read32(header + 128) == 0xd, "incorrect provider Mach-O version or layout");
    const auto owner = context.provider_image_at(data);
    expect(owner && owner->symbol == "_counter" && owner->path == header + 152 && lookup(owner->path) == header,
           "provider alias or install name was unstable");
    publish("_counter", data + 8);
    expect(lookup(data) == header && lookup(data + 8) == header, "replacing one alias discarded a live export");
    publish("__counter", data + 8);
    expect(!lookup(data) && lookup(data + 8) == header, "replaced provider address survived re-registration");
    publish("_also_in_main", main_header + 0x500);
    const auto internal = context.install_function("_private", [](auto&, auto&) {}, "alchemy.internal");
    expect(lookup(main_header + 0x500) == main_header && !lookup(internal), "provider shadowed a file image or exposed an internal call");
    const auto system_header = lookup(image_at->address);
    const auto handle = loader.open("/usr/lib/libSystem.dylib", 2 | 4);
    const auto get_header = [&] { return engine.invoke_callback(from_handle->address, std::array<std::uint64_t, 1>{handle}); };
    expect(system_header && system_header != header && get_header() == system_header &&
           loader.close(handle) && !get_header() && lookup(image_at->address) == system_header,
           "provider header lifetime followed the handle instead of the process");
    expect(context.images().size() == images.size(), "provider metadata leaked into executable image enumeration");
}

void persistent_loader_tests() {
    const LoaderFiles files;
    const auto& directory = files.directory;
    const auto write = [&](std::string_view name, const auto& bytes) { return files.write(name, bytes); };
    auto executable = image();
    const auto symbols = command(executable, 0x2, 24);
    put32(executable, symbols + 8, 0x2600); put32(executable, symbols + 12, 4);
    put32(executable, symbols + 16, 0x2700); put32(executable, symbols + 20, 32);
    text(executable, 0x2701, "_internal");
    for (unsigned index = 0; index < 4; ++index) {
        const auto at = 0x2600 + index * 16;
        // A regular section symbol, an undefined reference, a stab and a bad string index.
        put32(executable, at, index == 3 ? 32 : 1);
        put32(executable, at + 4, index == 1 ? 1 : index == 2 ? 0x1ee : 0x10e);
        put64(executable, at + 8, preferred + 0x500 + index);
    }
    const auto main = write("main", executable);
    auto plugin = image(8); exports(plugin, "_answer", 0, 0x500); const auto source = write("plugin.bundle", plugin);
    auto broken = image(8); dependency(broken, "@loader_path/missing.dylib"); const auto broken_source = write("broken.bundle", broken);
    transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
    alchemy::ProcessContext context(engine, [](unsigned, std::span<const std::uint8_t> bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
    context.working_directory = directory;
    alchemy::ModuleLoader loader(context, main);
    expect(loader.load_main() == preferred + 0x500, "persistent loader entry incorrect");
    loader.initialize({});
    const auto dladdr = context.resolve("/usr/lib/libSystem.B.dylib", "_dladdr");
    const auto image_at = context.resolve("/usr/lib/libSystem.B.dylib", "_dyld_image_header_containing_address");
    const auto info = context.allocate_guest(32);
    const std::array<std::uint64_t, 2> location{preferred + 0x504, info};
    expect(dladdr && engine.invoke_callback(dladdr->address, location) == 1 &&
           engine.read64(info + 8) == preferred && engine.read64(info + 24) == preferred + 0x500,
           "dladdr missed a local symbol or selected an invalid nlist entry");
    const auto local_name = static_cast<transmute::GuestMemory&>(engine).read_string(engine.read64(info + 16), 1, 16);
    expect(std::string(local_name.begin(), local_name.end()) == "internal" &&
           !loader.symbol(UINT64_MAX - 1, "internal"), "debug symbols must be named but never exported");
    expect(image_at && engine.invoke_callback(image_at->address, location) == preferred &&
           engine.invoke_callback(image_at->address, std::array<std::uint64_t, 1>{info}) == 0,
           "dyld image lookup returned a fallback image for a heap address");
    const auto before = context.images().size();
    fails([&] { static_cast<void>(loader.open(broken_source.string(), 2)); }, "missing guest dylib");
    expect(context.images().size() == before, "failed load published image metadata");
    auto strong = image(8); dependency(strong, "/usr/lib/libSystem.B.dylib");
    std::vector<std::uint8_t> missing_bind{0x11, 0x40};
    for (const auto byte : std::string("_strong_missing")) missing_bind.push_back(static_cast<std::uint8_t>(byte));
    missing_bind.insert(missing_bind.end(), {0, 0x71, 0, 0x90, 0});
    classic(strong, {{{}, missing_bind, {}, {}}});
    const auto strong_source = write("strong.bundle", strong);
    fails([&] { static_cast<void>(loader.open(strong_source.string(), 2)); }, "unresolved strong import");
    expect(context.images().size() == before && !engine.query_region(0x200000000ULL), "binding failure leaked guest mappings");
    const auto handle = loader.open(source.string(), 2 | 4 | 0x80); // RTLD_NODELETE
    const auto answer = loader.symbol(handle, "answer");
    expect(answer && answer->kind == alchemy::ExportKind::function, "plugin function resolution failed");
    const auto header_for = context.resolve("/usr/lib/libSystem.B.dylib", "__dyld_get_dlopen_image_header");
    const auto header = [&](std::uint64_t token) {
        expect(header_for.has_value(), "missing dyld handle lookup");
        return engine.invoke_callback(header_for->address, std::array<std::uint64_t, 1>{token});
    };
    const auto plugin_header = context.images().back().header;
    expect(plugin_header && header(handle) == plugin_header && !header(plugin_header),
           "dyld confused a dlopen handle with a Mach header");
    if (reference_jit) {
        engine.set_jit_enabled(true);
        engine.set_jit_profiling(true);
    }
    expect(engine.invoke_callback(answer->address, std::span<const std::uint64_t>{}) == 7, "mapped plugin code did not execute");
    if (reference_jit) expect(engine.jit_stats().native_guest_instructions > 0, "plugin's translated blocks did not execute");
    expect(!loader.symbol(UINT64_MAX - 1, "answer"), "RTLD_LOCAL symbol leaked globally");
    expect(loader.close(handle) && !loader.close(handle), "dynamic handle references incorrect");
    expect(!header(handle), "closed handle still resolved to an image");
    fails([&] { static_cast<void>(loader.symbol(handle, "answer")); }, "closed");
    const auto again = loader.open(source.string(), 2 | 0x10);
    expect(header(again) == plugin_header, "RTLD_NOLOAD handle lost the resident image");
    expect(again != 0 && context.images().size() == before + 1, "resident module reopen duplicated image");
    expect(loader.symbol(UINT64_MAX - 1, "answer").has_value(), "RTLD_GLOBAL promotion failed");
    fails([&] { static_cast<void>(loader.open(source.string(), 0x80000000)); }, "flags");

    // Global coalescing has to probe past a weak definition, then switch
    // names on the re-export edge. A lookup before the second dlopen
    // must not make the earlier result permanent.
    constexpr auto global = UINT64_MAX - 1;
    constexpr auto shared_name = "long_export_shared_between_multiple_images";
    auto weak = image(8);
    exports(weak, "_" + std::string(shared_name), 4, 0x500);
    const auto weak_handle = loader.open(write("weak.bundle", weak).string(), 2 | 8);
    const auto first = loader.symbol(weak_handle, shared_name);
    const auto initial = loader.symbol(global, shared_name);
    expect(first && initial && initial->address == first->address, "weak definition missing from global scope");
    auto leaf = image(6, false, "@loader_path/leaf.dylib");
    exports(leaf, "_implementation", 0, 0x500);
    write("leaf.dylib", leaf);
    auto umbrella = image(8);
    dependency(umbrella, "@loader_path/leaf.dylib", true);
    exports(umbrella, "_" + std::string(shared_name), 8, 1, "_implementation");
    const auto umbrella_handle = loader.open(write("umbrella.bundle", umbrella).string(), 2 | 8);
    const auto resolved = loader.symbol(global, shared_name);
    const auto implementation = loader.symbol(umbrella_handle, "implementation");
    expect(resolved && implementation && resolved->address == implementation->address &&
           resolved->address != first->address, "strong renamed re-export did not override the weak definition");
    expect(!loader.symbol(global, "long_export_shared_between_multiple_imageS"), "near miss matched an export");

    const auto tls_storage = context.allocate_guest(16);
    static_cast<void>(context.install_function("__tlv_bootstrap", [tls_storage](auto& state, auto&) { state.x[0] = tls_storage; }));
    auto tls_image = image(8, true); put64(tls_image, 0x1000, 42); exports(tls_image, "_tls", 1, 0x1010);
    const auto tls_source = write("tls.bundle", tls_image);
    const auto tls_handle = loader.open(tls_source.string(), 2 | 4);
    const auto tls_symbol = loader.symbol(tls_handle, "tls");
    expect(tls_symbol && tls_symbol->kind == alchemy::ExportKind::thread_local_descriptor, "TLS descriptor export lost kind");
    const auto published = context.images().back();
    expect(published.tls.size() == 1 && published.tls[0].initial_data.size() == 16 &&
           published.tls[0].initial_data[0] == 42, "relocated TLS template not published");
    expect(engine.read64(tls_symbol->address + 8) == published.module_id && engine.read64(tls_symbol->address + 16) == 0,
           "TLS descriptor module or template offset incorrect");
    const auto name = context.allocate_guest(4);
    transmute::GuestMemory& memory = engine;
    memory.write8(name, 't'); memory.write8(name + 1, 'l'); memory.write8(name + 2, 's'); memory.write8(name + 3, 0);
    const auto dlsym = context.resolve("/usr/lib/libSystem.B.dylib", "_dlsym");
    const std::array<std::uint64_t, 2> lookup{tls_handle, name};
    expect(dlsym && engine.invoke_callback(dlsym->address, lookup) == tls_storage,
           "guest dlsym returned a TLS descriptor instead of calling-thread storage");
    // An unversioned framework path names the provider identity of its current version (the Swift concurrency
    // runtime dlopens ".../CoreFoundation.framework/CoreFoundation" with RTLD_NOLOAD and looks up CFRunLoopRun).
    context.install_export("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", "_CFRunLoopRun",
                           {0x1234, alchemy::ExportKind::function});
    for (const auto* path : {"/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
                             "/System/Library/Frameworks/CoreFoundation.framework/Versions/Current/CoreFoundation"}) {
        const auto framework = loader.open(path, 1 | 0x10);   // RTLD_LAZY | RTLD_NOLOAD
        const auto found = loader.symbol(framework, "CFRunLoopRun");
        expect(found && found->address == 0x1234, "dlsym on an unversioned framework handle missed its provider's export");
    }
}

// Darwin's libSystem re-exports libunwind: a libSystem-ordinal import of an
// unwinder symbol binds to the resident guest LLVM libunwind, ahead of the
// provider's (diagnostic) fallback resolver, for ordinal and dlsym lookups.
void libsystem_unwinder_reexport_tests() {
    const auto directory = std::filesystem::temp_directory_path() /
        ("alchemy-unwind-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory / "runtime");
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code error; std::filesystem::remove_all(path, error); } } cleanup{directory};
    const auto write = [&](const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        expect(static_cast<bool>(output), "cannot write authored test image"); return path;
    };
    auto unwinder = image(6);
    text(unwinder, 32 + 3 * 72 + 24, "/usr/lib/libunwind.dylib");
    dependency(unwinder, "/usr/lib/libSystem.B.dylib");
    exports(unwinder, "__Unwind_Resume", 0, 0x504);
    write(directory / "runtime" / "libunwind.dylib", unwinder);
    {   // Apple runtime identities are accepted only with matching provenance.
        std::ofstream provenance(directory / "runtime" / "provenance.json", std::ios::binary);
        provenance << "{\"source\":\"https://github.com/llvm/llvm-project\",\"outputs\":[{\"name\":\"libunwind.dylib\",\"sha256\":\""
                   << alchemy::sha256_file(directory / "runtime" / "libunwind.dylib") << "\"}]}";
    }
    const auto bind = [](std::uint8_t ordinal, std::string_view name) {
        std::vector<std::uint8_t> stream{static_cast<std::uint8_t>(0x10 | ordinal), 0x40};
        for (const auto byte : name) stream.push_back(static_cast<std::uint8_t>(byte));
        stream.insert(stream.end(), {0, 0x71, 0, 0x90, 0});
        return stream;
    };
    auto user = image(8); dependency(user, "/usr/lib/libunwind.dylib"); dependency(user, "/usr/lib/libSystem.B.dylib");
    exports(user, "_slot", 0, 0x1000);
    classic(user, {{{}, bind(2, "__Unwind_Resume"), {}, {}}});
    const auto user_source = write(directory / "user.bundle", user);
    auto unrelated = image(8); dependency(unrelated, "/usr/lib/libSystem.B.dylib");
    classic(unrelated, {{{}, bind(1, "__Unwind_NotExported"), {}, {}}});
    const auto unrelated_source = write(directory / "unrelated.bundle", unrelated);
    auto executable = image();
    dependency(executable, "/usr/lib/libSystem.B.dylib");
    const auto main = write(directory / "main", executable);
    transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
    alchemy::ProcessContext context(engine, [](unsigned, std::span<const std::uint8_t> bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
    context.working_directory = directory;
    constexpr std::uint64_t fallback = 0xdead0000ULL;
    context.base_resolver = [fallback](std::string_view library, std::string_view symbol) -> std::optional<std::uint64_t> {
        if (library == "/usr/lib/libSystem.B.dylib" && symbol == "__Unwind_NotExported") return fallback;
        if (library == "/usr/lib/libSystem.B.dylib" && symbol == "__Unwind_Resume") return fallback;
        return std::nullopt;
    };
    std::vector<std::uint64_t> initialized;
    context.initialize_image = [&](std::uint64_t id) { initialized.push_back(id); };
    alchemy::ModuleLoader loader(context, main, {}, {}, {directory / "runtime"});
    static_cast<void>(loader.load_main());
    loader.initialize({});
    const auto loaded = context.images();
    expect(loaded.size() == 2 && initialized == std::vector<std::uint64_t>{loaded[1].module_id, loaded[0].module_id},
           "libSystem-only main did not initialize its implicit unwinder first");
    const auto user_handle = loader.open(user_source.string(), 2 | 4);
    expect(initialized.size() == 3, "an explicit dependency initialized the unwinder twice");
    const auto unwind_handle = loader.open("/usr/lib/libunwind.dylib", 2 | 4 | 0x10);
    const auto resume = loader.symbol(unwind_handle, "_Unwind_Resume");
    expect(resume && resume->address != fallback && engine.read32(resume->address) == 0xd65f03c0, "guest libunwind export missing");
    const auto slot = loader.symbol(user_handle, "slot");
    expect(slot && engine.read64(slot->address) == resume->address, "libSystem ordinal did not bind the guest libunwind export");
    const auto system = loader.open("/usr/lib/libSystem.B.dylib", 2);
    const auto via_system = loader.symbol(system, "_Unwind_Resume");
    expect(via_system && via_system->address == resume->address, "dlsym(libSystem) missed the libunwind re-export");
    const auto via_default = loader.symbol(UINT64_MAX - 1, "_Unwind_Resume");
    expect(via_default && via_default->address == resume->address, "dlsym(RTLD_DEFAULT) missed the libunwind re-export");
    const auto other = loader.open(unrelated_source.string(), 2 | 4);
    expect(other != 0, "non-unwinder libSystem import lost its provider fallback");
}

// A provider identity's companion (runtime_libraries.hpp companion_identity):
// Foundation.framework's Swift names come from the guest libswiftFoundation,
// loaded only for an image importing a name the provider lacks.
void provider_companion_tests() {
    const auto directory = std::filesystem::temp_directory_path() /
        ("alchemy-companion-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory / "runtime");
    std::filesystem::create_directories(directory / "empty-runtime");
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code error; std::filesystem::remove_all(path, error); } } cleanup{directory};
    const auto write = [&](const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        expect(static_cast<bool>(output), "cannot write authored test image"); return path;
    };
    constexpr std::string_view foundation = "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation";
    // Binds each name of `names` from dylib ordinal 1 into consecutive __DATA slots.
    const auto binds = [](std::initializer_list<std::string_view> names) {
        std::vector<std::uint8_t> stream{0x11, 0x71, 0};
        for (const auto name : names) {
            stream.push_back(0x40);
            for (const auto byte : name) stream.push_back(static_cast<std::uint8_t>(byte));
            stream.push_back(0); stream.push_back(0x90);
        }
        stream.push_back(0);
        return stream;
    };
    // The companion: binds a provider name itself (no cycle) and exports a Swift name the provider lacks.
    auto companion = image(6, false, "/usr/lib/swift/libswiftFoundation.dylib");
    dependency(companion, foundation);
    exports(companion, "_$s10Foundation9SwiftOnlyVMn", 0, 0x504);
    classic(companion, {{{}, binds({"_provided"}), {}, {}}});
    write(directory / "runtime" / "libswiftFoundation.dylib", companion);
    {
        std::ofstream provenance(directory / "runtime" / "provenance.json", std::ios::binary);
        provenance << "{\"source\":\"https://github.com/swiftlang/swift\",\"outputs\":[{\"name\":\"libswiftFoundation.dylib\",\"sha256\":\""
                   << alchemy::sha256_file(directory / "runtime" / "libswiftFoundation.dylib") << "\"}]}";
    }
    // Optional C and Objective-C imports don't need the Swift companion.
    auto plain = image(8); dependency(plain, foundation);
    exports(plain, "_feature_slots", 0, 0x1000);
    std::vector<std::uint8_t> probe = binds({"_provided"});
    probe.pop_back();
    for (const std::string_view name : {"_NSNewerFeature", "_OBJC_CLASS_$_OptionalFeature", "_NSAvailable"}) {
        probe.push_back(0x41);   // BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM | BIND_SYMBOL_FLAGS_WEAK_IMPORT
        for (const auto byte : name) probe.push_back(static_cast<std::uint8_t>(byte));
        probe.insert(probe.end(), {0, 0x90});
    }
    probe.push_back(0);
    classic(plain, {{{}, probe, {}, {}}});
    const auto plain_source = write(directory / "plain.bundle", plain);
    auto user = image(8); dependency(user, foundation);
    exports(user, "_slots", 0, 0x1000);
    classic(user, {{{}, binds({"_provided", "_$s10Foundation9SwiftOnlyVMn"}), {}, {}}});
    const auto user_source = write(directory / "user.bundle", user);
    const auto main = write(directory / "main", image());
    constexpr std::uint64_t provided = 0xf00d0000ULL;
    const auto setup = [&](transmute::ReferenceEngine& engine, alchemy::ProcessContext& context) {
        context.working_directory = directory;
        context.base_resolver = [provided](std::string_view library, std::string_view symbol) -> std::optional<std::uint64_t> {
            if (library == "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation" && symbol == "_provided") return provided;
            return std::nullopt;
        };
        static_cast<void>(engine);
    };
    {   // Model the diagnostic resolver without changing process-wide probe settings.
        transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
        alchemy::ProcessContext context(engine, [](unsigned, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
        context.working_directory = directory;
        context.base_resolver = [foundation, provided](std::string_view library, std::string_view name)
                -> std::optional<std::uint64_t> {
            if (library != foundation) return std::nullopt;
            if (name == "_NSAvailable") return provided;
            if (alchemy::ProcessContext::in_runtime_lookup()) return std::nullopt;
            return 0xcafe;
        };
        alchemy::ModuleLoader loader(context, main);
        static_cast<void>(loader.load_main());
        loader.initialize({});
        const auto slots = loader.symbol(loader.open(plain_source.string(), 2 | 4), "feature_slots");
        expect(slots && engine.read64(slots->address) == 0xcafe, "diagnostic fallback lost a strong binding");
        expect(!engine.read64(slots->address + 8) && !engine.read64(slots->address + 16),
               "diagnostic resolver invented an absent weak import");
        expect(engine.read64(slots->address + 24) == provided && !alchemy::ProcessContext::in_runtime_lookup(),
               "weak lookup suppressed a real export or leaked its scope");
    }
    // Foundation can be installed as a provider before the guest links it.
    // Its default forwarding is inactive only for a known bare libobjc client.
    enum class Client { bare, linked, root_import, service_import, implicit, flat };
    for (const auto client : {Client::bare, Client::linked, Client::root_import,
                              Client::service_import, Client::implicit, Client::flat}) {
        constexpr auto objc = "/usr/lib/libobjc.A.dylib";
        auto executable = image();
        dependency(executable, objc);
        dependency(executable, "/usr/lib/libSystem.B.dylib");
        const bool direct = client == Client::root_import || client == Client::service_import;
        if (client == Client::linked || direct) dependency(executable, foundation);
        if (client == Client::flat) put32(executable, 24, 5);
        const auto symbol = client == Client::implicit ? "_OBJC_CLASS_$_NSString" :
                            client == Client::service_import ? "_provided" : "_OBJC_CLASS_$_NSObject";
        auto binding = binds({symbol});
        if (direct) binding.front() = 0x13; // third dylib, Foundation
        classic(executable, {{{}, binding, {}, {}}});
        transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
        alchemy::ProcessContext context(engine, [](unsigned, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
        setup(engine, context);
        context.install_export(direct ? std::string(foundation) : objc, symbol, {provided, alchemy::ExportKind::data});
        alchemy::ModuleLoader loader(context, write(directory / "objc-main", executable));
        static_cast<void>(loader.load_main());
        expect(context.objc_runtime_only == (client == Client::bare), "incorrect Objective-C forwarding policy at launch");
        const bool static_only = client == Client::bare || client == Client::linked || client == Client::root_import;
        expect(context.can_fork_static_objc() == static_only, "incorrect static Objective-C fork eligibility");
        if (!static_only) continue;
        fails([&] { static_cast<void>(loader.open(user_source.string(), 2 | 4)); }, "unresolved strong import");
        expect(context.objc_runtime_only == (client == Client::bare) && context.can_fork_static_objc(),
               "a failed framework dependency load changed forwarding or fork eligibility");
        const auto handle = loader.open(foundation, 2 | 4);
        expect(!context.objc_runtime_only && loader.close(handle) && !context.objc_runtime_only,
               "local Foundation dlopen did not activate resident forwarding");
        expect(!context.can_fork_static_objc(), "dlclose restored a static Objective-C layout after a loader mutation");
    }
    {   // Binding: the provider first, then the companion; only an image that misses loads it.
        transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
        alchemy::ProcessContext context(engine, [](unsigned, std::span<const std::uint8_t> bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
        setup(engine, context);
        alchemy::ModuleLoader loader(context, main, {}, {}, {directory / "runtime"});
        static_cast<void>(loader.load_main());
        loader.initialize({});
        const auto images = context.images().size();
        static_cast<void>(loader.open(plain_source.string(), 2 | 4));
        expect(context.images().size() == images + 1, "an image without provider misses loaded the companion");
        fails([&] { static_cast<void>(loader.open("/usr/lib/swift/libswiftFoundation.dylib", 2 | 0x10)); }, "not resident");
        const auto user_handle = loader.open(user_source.string(), 2 | 4);
        expect(context.images().size() == images + 3, "the companion was not loaded for a provider miss");
        const auto companion_handle = loader.open("/usr/lib/swift/libswiftFoundation.dylib", 2 | 4 | 0x10);
        const auto swift_only = loader.symbol(companion_handle, "$s10Foundation9SwiftOnlyVMn");
        expect(swift_only && engine.read32(swift_only->address) == 0xd65f03c0, "companion export missing");
        const auto slots = loader.symbol(user_handle, "slots");
        expect(slots && engine.read64(slots->address) == provided, "a provider name did not bind to the provider");
        expect(engine.read64(slots->address + 8) == swift_only->address, "a provider miss did not bind to the companion export");
        const auto via_provider = loader.symbol(loader.open(std::string(foundation), 2), "$s10Foundation9SwiftOnlyVMn");
        expect(via_provider && via_provider->address == swift_only->address, "dlsym(Foundation) missed the companion export");
    }
    {   // Without the companion in the runtime directories: unresolved, as before.
        transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
        alchemy::ProcessContext context(engine, [](unsigned, std::span<const std::uint8_t> bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
        setup(engine, context);
        alchemy::ModuleLoader loader(context, main, {}, {}, {directory / "empty-runtime"});
        static_cast<void>(loader.load_main());
        loader.initialize({});
        static_cast<void>(loader.open(plain_source.string(), 2 | 4));
        expect(!context.load_swift_core(), "an empty runtime directory supplied Swift Core");
        fails([&] { static_cast<void>(loader.open(user_source.string(), 2 | 4)); }, "unresolved strong import");
        expect(!loader.symbol(loader.open(std::string(foundation), 2), "$s10Foundation9SwiftOnlyVMn"), "a missing companion answered dlsym");
    }
    {   // dlsym on a provider handle loads the companion at run time.
        transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
        alchemy::ProcessContext context(engine, [](unsigned, std::span<const std::uint8_t> bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
        setup(engine, context);
        alchemy::ModuleLoader loader(context, main, {}, {}, {directory / "runtime"});
        static_cast<void>(loader.load_main());
        loader.initialize({});
        const auto images = context.images().size();
        const auto handle = loader.open(std::string(foundation), 2);
        expect(!loader.symbol(handle, "NSNewerFeature") && context.images().size() == images,
               "dlsym of a missing C name loaded the companion");
        const auto found = loader.symbol(handle, "$s10Foundation9SwiftOnlyVMn");
        expect(found && engine.read32(found->address) == 0xd65f03c0 && context.images().size() == images + 1,
               "dlsym(Foundation) did not load the companion");
    }
    // Foundation exposes standard-library classes even to clients that do
    // not import Swift symbols. Only a class miss should bring in the pack.
    constexpr std::string_view core = "/usr/lib/swift/libswiftCore.dylib";
    const auto pack = directory / "swift";
    std::filesystem::create_directories(pack);
    auto runtime = image(6, false, core);
    exports(runtime, "_swift_marker", 0, 0x504);
    const auto file = write(pack / "libswiftCore.dylib", runtime);
    {
        std::ofstream provenance(pack / "provenance.json", std::ios::binary);
        provenance << "{\"source\":\"https://github.com/swiftlang/swift\",\"outputs\":[{\"name\":\"libswiftCore.dylib\",\"sha256\":\""
                   << alchemy::sha256_file(file) << "\"}]}";
    }
    for (const bool linked : {true, false}) {
        auto executable = image();
        if (linked) dependency(executable, foundation);
        transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
        alchemy::ProcessContext context(engine, [](unsigned, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
        setup(engine, context);
        {
            alchemy::ModuleLoader loader(context, write(directory / "swift-main", executable), {}, {}, {pack});
            static_cast<void>(loader.load_main());
            loader.initialize({});
            if (!linked) {
                expect(!context.load_swift_core(), "a client without Foundation loaded Swift Core");
                const auto handle = loader.open(foundation, 2 | 4);
                expect(loader.close(handle), "Foundation handle was not valid");
            }
            const auto images = context.images().size();
            expect(!loader.symbol(UINT64_MAX - 1, "swift_marker"), "Swift Core was loaded eagerly");
            expect(context.load_swift_core() && context.load_swift_core() &&
                   context.images().size() == images + 1 && loader.symbol(UINT64_MAX - 1, "swift_marker"),
                   "Foundation did not make Swift Core available exactly once");
        }
        expect(!context.load_swift_core, "class resolution retained a destroyed loader");
    }
    {
        write(file, image(6, false, "@rpath/other.dylib"));
        transmute::ReferenceEngine engine(transmute::ExecutionStart{preferred + 0x500});
        alchemy::ProcessContext context(engine, [](unsigned, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; });
        setup(engine, context);
        alchemy::ModuleLoader loader(context, main, {}, {}, {pack});
        static_cast<void>(loader.load_main());
        loader.initialize({});
        static_cast<void>(loader.open(foundation, 2));
        const auto images = context.images().size();
        fails([&] { static_cast<void>(context.load_swift_core()); }, "runtime library identity mismatch");
        expect(context.images().size() == images, "failed Swift Core lookup leaked an image");
    }
}

void fixture_tests(const std::filesystem::path& main, const std::string& plugin) {
    for (const bool jit : {false, true}) for (const auto base : std::array<std::uint64_t, 2>{preferred, 0x180000000ULL}) {
        if (jit && !reference_jit) continue;
        alchemy::RunOptions options; options.jit = jit; options.jit_stats = jit; options.load_base = base;
        std::string output;
        const std::array<std::string, 1> arguments{plugin};
        const auto result = alchemy::run_program(main, arguments, options,
            [&](unsigned descriptor, std::span<const std::uint8_t> bytes) {
                expect(descriptor == 1, "plugin fixture emitted stderr");
                output.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                return alchemy::OutputResult{bytes.size(), 0};
            });
        expect(result.exit_code == 0 && output == "Plugin: 25\n", "linked plugin fixture failed");
        if (jit) expect(result.jit.native_guest_instructions > 0, "plugin workload did not execute translated code");
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        registration_order_tests();
#ifdef ALCHEMY_FX_LOADER_REGISTRATION_ONLY
        std::cout << "Alchemy FX loader registration tests passed\n";
#else
        parser_tests();
        persistent_loader_tests();
        libsystem_unwinder_reexport_tests();
        provider_companion_tests();
        if (argc == 3) fixture_tests(argv[1], argv[2]);
        else if (argc == 2) {
            const auto inspected = alchemy::MachOImage::load(argv[1]);
            std::cout << "Parsed " << inspected.imports().size() << " imports, " << inspected.exports().size() << " exports\n";
        } else expect(argc == 1, "expected executable and plugin fixture paths");
        std::cout << "Alchemy loader expansion tests passed\n";
#endif
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
