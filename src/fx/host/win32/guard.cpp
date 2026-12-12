// win32 backend of fx/host/guard.hpp: structured exception handling.

#include "fx/host/guard.hpp"
#include "fx/host/guard_bytes.hpp"

#include <windows.h>

#include <cstring>
#include <emmintrin.h>

namespace transmute::fx::host {

namespace win32_guard {

int capture(void* exception_pointers, FaultRecord* out) noexcept {
    std::memcpy(out, static_cast<EXCEPTION_POINTERS*>(exception_pointers)->ExceptionRecord, sizeof(FaultRecord));
    return EXCEPTION_EXECUTE_HANDLER;
}

int memory_filter(unsigned long code) noexcept {
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_GUARD_PAGE
               ? EXCEPTION_EXECUTE_HANDLER
               : EXCEPTION_CONTINUE_SEARCH;
}

int access_filter(unsigned long code) noexcept {
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                                                  : EXCEPTION_CONTINUE_SEARCH;
}

} // namespace win32_guard

bool try_read32(std::uint64_t address, std::uint32_t& value) noexcept {
    __try {
        value = *reinterpret_cast<const volatile std::uint32_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool try_read64(std::uint64_t address, std::uint64_t& value) noexcept {
    __try {
        value = *reinterpret_cast<const volatile std::uint64_t __unaligned*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool try_copy(void* destination, const void* source, std::size_t size) noexcept {
    __try {
        std::memcpy(destination, source, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_move(void* destination, const void* source, std::size_t size) noexcept {
    __try {
        if (size >= 16 && size <= 96) {
            // Read the entire source before storing, including overlapping
            // moves. The two end blocks may overlap for nonmultiples of 16.
            const auto* src = static_cast<const std::uint8_t*>(source);
            auto* dst = static_cast<std::uint8_t*>(destination);
            const auto first = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
            const auto last = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size - 16));
            if (size > 32) {
                const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 16));
                const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size - 32));
                if (size > 64) {
                    // Six blocks fit the six volatile XMM registers on Win64.
                    const auto c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 32));
                    const auto d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size - 48));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 32), c);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size - 48), d);
                }
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 16), a);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size - 32), b);
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), first);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size - 16), last);
            return true;
        }
        std::memmove(destination, source, size);
        return true;
    } __except (win32_guard::memory_filter(GetExceptionCode())) {
        return false;
    }
}

bool guarded_fill(void* destination, int value, std::size_t size) noexcept {
    __try {
        if (size >= 16 && size <= 32) {
            auto* dst = static_cast<std::uint8_t*>(destination);
            const auto bytes = _mm_set1_epi8(static_cast<char>(value));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), bytes);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size - 16), bytes);
            return true;
        }
        std::memset(destination, value, size);
        return true;
    } __except (win32_guard::memory_filter(GetExceptionCode())) {
        return false;
    }
}

bool guarded_compare(const void* a, const void* b, std::size_t size, long long& result) noexcept {
    __try {
        result = guard_bytes::compare_bytes(static_cast<const std::uint8_t*>(a), static_cast<const std::uint8_t*>(b), size);
        return true;
    } __except (win32_guard::memory_filter(GetExceptionCode())) {
        return false;
    }
}

long long guarded_length(const std::uint8_t* address, unsigned width, std::size_t maximum) noexcept {
    if (maximum == 0) return 0;
    __try {
        std::size_t count = 0;
        if (width == 1) {
            count = guard_bytes::length8(address, maximum);
        } else {
            const auto* wide = reinterpret_cast<const std::uint16_t*>(address);
            while (count < maximum && wide[count] != 0) ++count;
        }
        return static_cast<long long>(count);
    } __except (win32_guard::memory_filter(GetExceptionCode())) {
        return -1;
    }
}

} // namespace transmute::fx::host
