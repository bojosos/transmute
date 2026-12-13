#pragma once

#include "alchemy/darwin_runtime.hpp"
#include "alchemy/macho.hpp"

#include <filesystem>
#include <vector>

namespace alchemy {

struct MachOX64Options {
    std::optional<std::uint64_t> load_base;
    std::uint64_t instruction_limit{1'000'000};
    std::uint64_t output_limit{16 * 1024 * 1024};
    std::uint64_t heap_limit{64 * 1024 * 1024};
    std::vector<std::filesystem::path> runtime_directories;
    std::uint64_t tls_limit{64 * 1024 * 1024};
};

// Checked Darwin x86_64 interpreter. argv includes argv[0]. The executable
// and verified runtime images share a private guest address space.
[[nodiscard]] transmute::RunResult run_macho_x64(
    MachOImage image, std::span<const std::string> argv, std::span<const std::string> envp = {},
    OutputWriter output = {}, const MachOX64Options& options = {});

} // namespace alchemy
