#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace alchemy::host::win32 {

// QPC samples bracket one timestamp-counter read. Only the aggregate
// process cycle count measures CPU work, including simultaneous threads.
struct ProcessCycles {
    std::uint64_t cycles, tsc, before, after;
};

class ProcessCpuClock {
public:
    ProcessCpuClock(std::uint64_t frequency, std::uint64_t limit_ns)
        : frequency_(frequency), limit_ns_(limit_ns) {}

    std::uint64_t read(std::uint64_t coarse, std::optional<ProcessCycles> sample) {
        reported_ = std::max(reported_, coarse);
        if (!sample || !frequency_ || !limit_ns_ || sample->after < sample->before) {
            base_.reset();
            return reported_;
        }
        const auto now = *sample;
        if (!base_ || coarse != coarse_ || now.cycles < previous_.cycles ||
            now.tsc <= previous_.tsc || now.before < previous_.after) {
            // A new accounting tick supersedes the entire estimate. Never
            // add cycles already included in the kernel's new CPU total.
            coarse_ = coarse;
            base_ = previous_ = now;
            return reported_;
        }
        const auto changed = now.cycles != previous_.cycles;
        previous_ = now;
        if (!changed) return reported_;

        // Bound calibration uncertainty to 1%, allowing for QPC rounding
        // at both ends. Accumulate short intervals without waiting.
        const auto shortest = now.before - base_->after;
        const auto longest = now.after - base_->before;
        if (shortest < 200 || longest - shortest > shortest / 100 - 2) return reported_;
        const auto seconds = (static_cast<double>(shortest) + static_cast<double>(longest)) /
                             (2.0 * static_cast<double>(frequency_));
        const auto hz = static_cast<double>(now.tsc - base_->tsc) / seconds;
        // Reject discontinuities and implausible rates, including after
        // VM migration. Do not infer the TSC rate from the CPU's boost MHz.
        if (!(hz >= 100'000'000 && hz <= 10'000'000'000.0)) {
            base_ = now;
            return reported_;
        }
        const auto ns = static_cast<double>(now.cycles - base_->cycles) * 1e9 / hz;
        const auto bound = std::min(limit_ns_, UINT64_MAX - coarse);
        const auto delta = ns < static_cast<double>(bound) ? static_cast<std::uint64_t>(ns) : bound;
        reported_ = std::max(reported_, coarse + delta);
        return reported_;
    }

private:
    std::uint64_t frequency_, limit_ns_, coarse_{}, reported_{};
    std::optional<ProcessCycles> base_;
    ProcessCycles previous_{};
};

} // namespace alchemy::host::win32
