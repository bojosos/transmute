#pragma once

// Shared scans used inside the platform memory-fault handlers in guard.cpp.
// Callers must establish the fault handler before accessing guest bytes.
#include <emmintrin.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace transmute::fx::host::guard_bytes {

// Bytes before the first zero, up to `maximum`: SSE2 over aligned 16-byte
// blocks. A block never crosses a page, so every block read holds a byte the
// byte-wise scan would read too (the first one starts at `p`'s block).
inline std::size_t length8(const std::uint8_t* p, std::size_t maximum) noexcept {
    const auto start = reinterpret_cast<std::uintptr_t>(p);
    const auto* block = reinterpret_cast<const __m128i*>(start & ~std::uintptr_t{15});
    const __m128i zero = _mm_setzero_si128();
    std::size_t count = 0;   // bytes of p before this block's first byte of p
    unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(block), zero))) >> (start & 15);
    std::size_t in_block = 16 - (start & 15);
    for (;;) {
        if (mask != 0) {
            const std::size_t n = count + static_cast<std::size_t>(std::countr_zero(mask));
            return n < maximum ? n : maximum;
        }
        count += in_block;
        if (count >= maximum) return maximum;
        ++block;
        in_block = 16;
        mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(block), zero)));
    }
}

inline long long compare_bytes(const std::uint8_t* x, const std::uint8_t* y, std::size_t size) noexcept {
    std::size_t i = 0;
    // End the last vector exactly at the limit. Any overlap is with a
    // prefix already found equal, so the first difference remains exact.
    while (size >= 16) {
        const __m128i u = _mm_loadu_si128(reinterpret_cast<const __m128i*>(x + i));
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(y + i));
        const auto equal = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(u, v)));
        if (equal != 0xffffu) {
            const auto k = static_cast<std::size_t>(std::countr_zero(~equal));
            return static_cast<long long>(x[i + k]) - y[i + k];
        }
        if (i == size - 16) return 0;
        i = size - i < 32 ? size - 16 : i + 16;
    }
    for (; i + 8 <= size; i += 8) {
        std::uint64_t u, v;
        std::memcpy(&u, x + i, 8);
        std::memcpy(&v, y + i, 8);
        if (u != v) {
            const auto k = static_cast<std::size_t>(std::countr_zero(u ^ v)) / 8;   // little-endian: the first byte
            return static_cast<long long>(x[i + k]) - y[i + k];
        }
    }
    for (; i < size; ++i)
        if (x[i] != y[i]) return static_cast<long long>(x[i]) - y[i];
    return 0;
}

} // namespace transmute::fx::host::guard_bytes
