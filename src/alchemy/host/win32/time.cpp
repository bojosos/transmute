#include "alchemy/host/time.hpp"

#include "alchemy/host/win32/win32.hpp"

#include <realtimeapiset.h>

#include <algorithm>

#if defined(_M_X64) && !defined(_M_ARM64EC)
#include "alchemy/host/win32/cpu_clock.hpp"
#include <emmintrin.h>
#include <intrin.h>
#include <cstring>
#include <mutex>
#endif

namespace alchemy::host::time {

std::uint64_t monotonic_ns() noexcept {
    ULONGLONG ticks = 0; // 100 ns units, excluding time asleep
    QueryUnbiasedInterruptTimePrecise(&ticks);
    return static_cast<std::uint64_t>(ticks) * 100;
}

std::int64_t realtime_ns() noexcept {
    FILETIME now{};
    GetSystemTimePreciseAsFileTime(&now);
    const auto ticks = (static_cast<std::uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    constexpr std::uint64_t unix_epoch = 116444736000000000ULL; // 1970-01-01 in FILETIME ticks
    return (static_cast<std::int64_t>(ticks) - static_cast<std::int64_t>(unix_epoch)) * 100;
}

std::uint32_t tick_ms() noexcept { return GetTickCount(); }

std::uint64_t continuous_ns() noexcept {
    ULONGLONG ticks = 0; // 100 ns units, including time asleep
    QueryInterruptTimePrecise(&ticks);
    return static_cast<std::uint64_t>(ticks) * 100;
}
namespace {
std::uint64_t cpu_ns(const FILETIME& kernel, const FILETIME& user) {
    const auto ticks = [](const FILETIME& time) { return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 100;
}

#if defined(_M_X64) && !defined(_M_ARM64EC)
// Microsoft documents QueryProcessCycleTime as aggregate kernel + user
// cycles. The QueryThreadCycleTime remarks warn against assuming a fixed
// rate on arbitrary machines. Limit this refinement to invariant x64 TSCs
// and the Hyper-V virtual TSC (which may change rate on live migration).
// https://learn.microsoft.com/windows/win32/api/realtimeapiset/nf-realtimeapiset-queryprocesscycletime
// https://learn.microsoft.com/windows/win32/api/realtimeapiset/nf-realtimeapiset-querythreadcycletime
// See also Chromium base/cpu.cc and base/time/time_win.cc for these gates.
bool stable_tsc() {
    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    if (info.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64) return false;
    int data[4]{};
    __cpuid(data, static_cast<int>(0x80000000U));
    if (static_cast<unsigned>(data[0]) >= 0x80000007U) {
        __cpuid(data, static_cast<int>(0x80000007U));
        if (data[3] & (1 << 8)) return true;
    }
    __cpuid(data, 1);
    if (!(static_cast<unsigned>(data[2]) & (1U << 31))) return false;
    __cpuid(data, 0x40000000);
    return std::memcmp(data + 1, "Microsoft Hv", 12) == 0;
}

struct Calibration {
    std::uint64_t frequency{}, limit_ns{};
};
Calibration calibration() {
    LARGE_INTEGER frequency{};
    DWORD adjustment{}, increment{};
    BOOL disabled{};
    if (!stable_tsc() || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
        !GetSystemTimeAdjustment(&adjustment, &increment, &disabled) || !increment) return {};
    // The system clock increment is only a conservative bound on how
    // far to interpolate. It never advances the CPU clock itself.
    return {static_cast<std::uint64_t>(frequency.QuadPart), 100ULL * increment};
}

std::optional<win32::ProcessCycles> process_cycles() {
    ULONG64 cycles{};
    LARGE_INTEGER before{}, after{};
    if (!QueryProcessCycleTime(GetCurrentProcess(), &cycles) || !QueryPerformanceCounter(&before)) return std::nullopt;
    _mm_lfence();
    const auto tsc = __rdtsc();
    _mm_lfence();
    if (!QueryPerformanceCounter(&after) || before.QuadPart < 0 || after.QuadPart < 0) return std::nullopt;
    return win32::ProcessCycles{cycles, tsc, static_cast<std::uint64_t>(before.QuadPart),
                                static_cast<std::uint64_t>(after.QuadPart)};
}
#endif
} // namespace
Result<std::uint64_t> process_cpu_ns() {
#if defined(_M_X64) && !defined(_M_ARM64EC)
    static const auto timing = calibration();
    static std::mutex sample_mutex;
    std::unique_lock lock(sample_mutex, std::defer_lock);
    if (timing.frequency) lock.lock();
#endif
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return win32::last_error();
    const auto coarse = cpu_ns(kernel, user);
#if defined(_M_X64) && !defined(_M_ARM64EC)
    if (timing.frequency) {
        static win32::ProcessCpuClock counter(timing.frequency, timing.limit_ns);
        return counter.read(coarse, process_cycles());
    }
#endif
    return coarse;
}
Result<std::uint64_t> thread_cpu_ns() {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return win32::last_error();
    return cpu_ns(kernel, user);
}
void sleep_ns(std::uint64_t duration) noexcept {
    if (!duration) return;
    // Sleep rounds up to the timer resolution (15.6 ms by default). A
    // per-thread high-resolution waitable timer sleeps the requested time
    // without raising the system-wide timer resolution.
    struct Precise {
        HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Precise() { if (handle) CloseHandle(handle); }
    };
    thread_local Precise timer;
    if (timer.handle) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(std::max<std::uint64_t>(1, std::min<std::uint64_t>(duration / 100, INT64_MAX)));
        if (SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(timer.handle, INFINITE) == WAIT_OBJECT_0)
            return;
    }
    const auto milliseconds = (duration + 999'999) / 1'000'000;
    Sleep(milliseconds >= INFINITE ? INFINITE - 1 : static_cast<DWORD>(milliseconds));
}

// ---- Timer (thread-pool timers) ----

struct Timer::State {
    std::function<void()> callback;
    PTP_TIMER timer{};
    ~State() {
        if (!timer) return;
        SetThreadpoolTimer(timer, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timer, TRUE);
        CloseThreadpoolTimer(timer);
    }
};

Result<Timer> Timer::create(std::function<void()> callback) {
    if (!callback) return Error::invalid_argument;
    auto state = std::make_unique<State>();
    state->callback = std::move(callback);
    state->timer = CreateThreadpoolTimer([](PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) { static_cast<State*>(context)->callback(); },
                                         state.get(), nullptr);
    if (!state->timer) return win32::last_error();
    Timer timer;
    timer.state_ = std::move(state);
    return timer;
}

Timer::Timer() = default;
Timer::Timer(Timer&&) noexcept = default;
Timer& Timer::operator=(Timer&&) noexcept = default;
Timer::~Timer() = default;

Status Timer::schedule(std::uint64_t due_ns, std::uint64_t period_ns) {
    if (!state_) return Error::bad_handle;
    // A negative FILETIME is relative, in 100 ns units; the period is in milliseconds.
    const auto due = -static_cast<std::int64_t>(std::min<std::uint64_t>(due_ns / 100, 0x7fffffffffffffffULL));
    FILETIME when{static_cast<DWORD>(due), static_cast<DWORD>(static_cast<std::uint64_t>(due) >> 32)};
    const auto period = static_cast<DWORD>(std::min<std::uint64_t>(period_ns / 1'000'000, 0xffffffffULL));
    SetThreadpoolTimer(state_->timer, &when, period, 0);
    return {};
}

void Timer::cancel() noexcept {
    if (!state_) return;
    SetThreadpoolTimer(state_->timer, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(state_->timer, TRUE);
}

} // namespace alchemy::host::time
