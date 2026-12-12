#pragma once

#include "alchemy/darwin/libsystem/services_impl.hpp"

namespace alchemy::services_detail {

// Virtual executables have no backing bytes. Give stat and lstat a common,
// read-only identity for launchers which check the path before calling exec.
inline std::uint64_t program_stat(transmute::GuestMemory& memory, std::uint64_t result, std::string_view path) {
    validate(memory, result, 144, true);
    memory.fill_bytes(result, 0, 144);
    memory.write32(result + 4, 0100555 | (1u << 16)); // regular, r-x, one link
    std::uint64_t inode = 14695981039346656037ull;
    for (const unsigned char c : path) inode = (inode ^ c) * 1099511628211ull;
    memory.write64(result + 8, inode);
    memory.write32(result + 112, 4096);
    return 0;
}

} // namespace alchemy::services_detail
