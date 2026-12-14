#pragma once

#include "transmute/a64.hpp"

#include <cerrno>
#include <cfenv>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace alchemy::numeric_detail {

// Scope host rounding, exception flags and errno to a single guest operation.
class FloatingEnvironment {
public:
    explicit FloatingEnvironment(std::uint32_t fpcr) : old_errno_(errno) {
        if (std::feholdexcept(&saved_)) throw std::runtime_error("Alchemy numeric: host floating-point environment is unavailable");
        const int modes[]{FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
        if (std::fesetround(modes[(fpcr >> 22) & 3])) {
            static_cast<void>(std::fesetenv(&saved_)); errno = old_errno_;
            throw std::runtime_error("Alchemy numeric: host floating-point rounding is unavailable");
        }
        errno = 0;
    }
    ~FloatingEnvironment() { static_cast<void>(std::fesetenv(&saved_)); errno = old_errno_; }
    FloatingEnvironment(const FloatingEnvironment&) = delete;
    FloatingEnvironment& operator=(const FloatingEnvironment&) = delete;
    std::uint32_t status() const {
        const auto flags = std::fetestexcept(FE_ALL_EXCEPT);
        return ((flags & FE_INVALID) ? 1U : 0U) | ((flags & FE_DIVBYZERO) ? 2U : 0U) |
            ((flags & FE_OVERFLOW) ? 4U : 0U) | ((flags & FE_UNDERFLOW) ? 8U : 0U) | ((flags & FE_INEXACT) ? 16U : 0U);
    }
private:
    std::fenv_t saved_{};
    int old_errno_{};
};

inline void merge_status(transmute::CpuState& state, std::uint32_t status) {
    if ((status << 8) & state.fpcr) throw std::runtime_error("Alchemy numeric: enabled floating-point exception trap requires guest signal delivery");
    state.fpsr |= status;
}

inline unsigned hex_digit(char c) {
    if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return static_cast<unsigned>(c - 'A') + 10;
    return 16;
}

// Both nan(tag) and strto*(nan(tag)) keep the low payload bits. Unsigned
// accumulation wraps even for arbitrarily long tags without setting errno.
inline std::uint64_t nan_bits(std::string_view tag, bool single) {
    unsigned base = 10;
    if (tag.starts_with("0x") || tag.starts_with("0X")) {
        base = 16;
        tag.remove_prefix(2);
    } else if (tag.starts_with('0')) base = 8;
    std::uint64_t payload = 0;
    for (const char c : tag) {
        const unsigned digit = hex_digit(c);
        if (digit >= base) { payload = 0; break; }
        payload = payload * base + digit;
    }
    return single ? 0x7fc00000ULL | (payload & 0x003fffffULL)
                  : 0x7ff8000000000000ULL | (payload & 0x0007ffffffffffffULL);
}

} // namespace alchemy::numeric_detail
