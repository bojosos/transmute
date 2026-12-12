// linux backend of fx/host/guard.hpp: the guarded memory helpers.
#include "fx/host/guard.hpp"
#include "fx/host/guard_bytes.hpp"

#include <cstring>

namespace transmute::fx::host {

using linux_guard::Filter;

bool try_read32(std::uint64_t address, std::uint32_t& value) noexcept {
    std::uint32_t read = 0;
    auto f = [&] { std::memcpy(&read, reinterpret_cast<const void*>(address), 4); };
    if (!linux_guard::run(f, Filter::any, nullptr)) return false;
    value = read;
    return true;
}

bool try_read64(std::uint64_t address, std::uint64_t& value) noexcept {
    std::uint64_t read = 0;
    auto f = [&] { std::memcpy(&read, reinterpret_cast<const void*>(address), 8); };
    if (!linux_guard::run(f, Filter::any, nullptr)) return false;
    value = read;
    return true;
}

bool try_copy(void* destination, const void* source, std::size_t size) noexcept {
    auto f = [&] { std::memcpy(destination, source, size); };
    return linux_guard::run(f, Filter::any, nullptr);
}

bool guarded_move(void* destination, const void* source, std::size_t size) noexcept {
    auto f = [&] { std::memmove(destination, source, size); };
    return linux_guard::run(f, Filter::memory, nullptr);
}

bool guarded_fill(void* destination, int value, std::size_t size) noexcept {
    auto f = [&] { std::memset(destination, value, size); };
    return linux_guard::run(f, Filter::memory, nullptr);
}

bool guarded_compare(const void* a, const void* b, std::size_t size, long long& result) noexcept {
    long long difference = 0;
    auto f = [&] {
        difference = guard_bytes::compare_bytes(static_cast<const std::uint8_t*>(a), static_cast<const std::uint8_t*>(b), size);
    };
    if (!linux_guard::run(f, Filter::memory, nullptr)) return false;
    result = difference;
    return true;
}

long long guarded_length(const std::uint8_t* address, unsigned width, std::size_t maximum) noexcept {
    if (maximum == 0) return 0;
    std::size_t count = 0;
    auto f = [&] {
        if (width == 1) {
            count = guard_bytes::length8(address, maximum);
        } else {
            const auto* wide = reinterpret_cast<const volatile std::uint16_t*>(address);
            while (count < maximum && wide[count] != 0) ++count;
        }
    };
    if (!linux_guard::run(f, Filter::memory, nullptr)) return -1;
    return static_cast<long long>(count);
}

} // namespace transmute::fx::host
