#include "alchemy/darwin_numeric.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <bit>
#include <cerrno>
#include <cfenv>
#include <cmath>
#include <complex>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string>

namespace alchemy {
namespace {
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
void merge_status(transmute::CpuState& state, std::uint32_t status) {
    if ((status << 8) & state.fpcr) throw std::runtime_error("Alchemy numeric: enabled floating-point exception trap requires guest signal delivery");
    state.fpsr |= status;
}
template<class R> R argument(const transmute::CpuState& state, unsigned index) {
    if constexpr (sizeof(R) == 4) return std::bit_cast<float>(static_cast<std::uint32_t>(state.v[index][0]));
    else return std::bit_cast<double>(state.v[index][0]);
}
template<class R> void result(transmute::CpuState& state, R value, unsigned index = 0) {
    if constexpr (sizeof(R) == 4) state.v[index][0] = std::bit_cast<std::uint32_t>(value);
    else state.v[index][0] = std::bit_cast<std::uint64_t>(value);
    state.v[index][1] = 0;
}
// AAPCS64 maps a C complex value to an HFA of two real components. Apple's
// long double is binary64, so the double-complex adapter also serves *l names.
template<class R> std::complex<R> complex_argument(const transmute::CpuState& state, unsigned first = 0) {
    return {argument<R>(state, first), argument<R>(state, first + 1)};
}
template<class R> void complex_result(transmute::CpuState& state, std::complex<R> value) {
    result(state, value.real()); result(state, value.imag(), 1);
}
template<class R> R rounded(R input, unsigned mode) {
    if (!std::isfinite(input) || input == R{}) return input;
    R value{};
    if (mode == 1) value = std::ceil(input);
    else if (mode == 2) value = std::floor(input);
    else if (mode == 3) value = std::trunc(input);
    else {
        const auto lower = std::floor(input), delta = input - lower;
        value = delta < R{0.5} ? lower : delta > R{0.5} ? lower + R{1} : std::fmod(lower, R{2}) == R{} ? lower : lower + R{1};
    }
    return value == R{} ? std::copysign(value, input) : value;
}
// The sign of Γ(x): negative for x in (-2k-1, -2k), k >= 0.
template<class R> std::int32_t gamma_sign(R x) {
    return x < R{} && std::floor(x) != x && static_cast<std::int64_t>(std::floor(x)) % 2 != 0 ? -1 : 1;
}
template<class R> bool is_snan(R value) noexcept {
    using U = std::conditional_t<sizeof(R) == 4, std::uint32_t, std::uint64_t>;
    constexpr U kExpMask = sizeof(R) == 4 ? static_cast<U>(0x7f800000u) : static_cast<U>(0x7ff0000000000000ull);
    constexpr U kSignBit = sizeof(R) == 4 ? static_cast<U>(0x80000000u) : static_cast<U>(0x8000000000000000ull);
    constexpr U kQuietBit = sizeof(R) == 4 ? static_cast<U>(0x00400000u) : static_cast<U>(0x0008000000000000ull);
    const U bits = std::bit_cast<U>(value) & ~kSignBit;
    return bits > kExpMask && (bits & kQuietBit) == 0;
}
template<class R> R quiet_snan(R value) noexcept {
    using U = std::conditional_t<sizeof(R) == 4, std::uint32_t, std::uint64_t>;
    constexpr U kQuietBit = sizeof(R) == 4 ? static_cast<U>(0x00400000u) : static_cast<U>(0x0008000000000000ull);
    std::feraiseexcept(FE_INVALID);
    return std::bit_cast<R>(std::bit_cast<U>(value) | kQuietBit);
}
template<class R> R ieee_pow(R x, R y) {
    // IEEE-754 / C99 exact identities: avoids glibc 2.39 powf(FLT_MAX, 1.0f)
    // raising spurious FE_INEXACT | FE_OVERFLOW under FE_UPWARD.
    if (y == R{0}) return is_snan(x) ? quiet_snan(x) : R{1};
    if (y == R{1}) return is_snan(x) ? quiet_snan(x) : x;
    if (x == R{1}) return is_snan(y) ? quiet_snan(y) : R{1};
    return std::pow(x, y);
}
template<class R> R ieee_asinh(R x) {
    // On platforms where long double has >=64-bit significand (x86-64 / aarch64 Linux),
    // compute binary64 asinh via long double to avoid glibc 2.39's >1.5 ULP error near
    // 0x1.fbdd0eedf8143p-3 while keeping exact rounding and FP exception flags.
    if constexpr (sizeof(R) == 8 && std::numeric_limits<long double>::digits >= 64) {
        if (x == R{0} || std::isinf(x)) return x;
        if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
        if (std::fabs(x) < 0x1p-28) return std::fma(-x, 0x1p-60, x);
        const int saved_round = std::fegetround();
        std::fesetround(FE_TONEAREST);
        const volatile long double vld = std::asinh(static_cast<long double>(x));
        std::feclearexcept(FE_ALL_EXCEPT);
        std::fesetround(saved_round);
        const long double ld = vld;
        const volatile double result_value = static_cast<double>(ld);
        std::feraiseexcept(FE_INEXACT);
        return result_value;
    } else {
        return std::asinh(x);
    }
}
template<class R> R ieee_log(R x) {
    if (x == R{1}) return R{0};
    return std::log(x);
}
template<class R> R ieee_log10(R x) {
    if (x == R{1}) return R{0};
    return std::log10(x);
}
template<class R> R ieee_log2(R x) {
    if (x == R{1}) return R{0};
    return std::log2(x);
}
template<class R> R ieee_atan(R x) {
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (x == R{0}) return x;
    const R ax = std::fabs(x);
    constexpr R kTiny = sizeof(R) == 8 ? static_cast<R>(0x1p-27) : static_cast<R>(0x1p-12);
    if (ax < kTiny) {
        const int r = std::fegetround();
        R res = x;
        if ((x > R{0} && (r == FE_DOWNWARD || r == FE_TOWARDZERO)) ||
            (x < R{0} && (r == FE_UPWARD || r == FE_TOWARDZERO))) {
            res = std::nextafter(x, R{0});
        }
        std::feraiseexcept(FE_INEXACT | (std::fabs(res) < std::numeric_limits<R>::min() ? FE_UNDERFLOW : 0));
        return res;
    }
    return std::atan(x);
}
template<class R> R ieee_atan2(R y, R x) {
    if (std::isnan(y)) return is_snan(y) ? quiet_snan(y) : y;
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (std::isinf(x) && x > R{0} && std::isfinite(y)) return std::copysign(R{0}, y);
    const R value = std::atan2(y, x);
    // Even when y/x is exact, its nonzero arctangent is inexact. Some host
    // libms return that ratio without raising any flags for tiny angles.
    if (y != R{0} && x > R{0} && std::fabs(value) < std::numeric_limits<R>::min())
        std::feraiseexcept(FE_UNDERFLOW | FE_INEXACT);
    return value;
}
template<class R> R ieee_exp2(R x) {
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (std::isinf(x)) return x > R{0} ? x : R{0};
    if (x == R{0}) return R{1};
    const R res = std::exp2(x);
    if (res == R{0}) std::feraiseexcept(FE_UNDERFLOW | FE_INEXACT);
    else if (res < std::numeric_limits<R>::min() && std::floor(x) != x)
        std::feraiseexcept(FE_UNDERFLOW | FE_INEXACT);
    return res;
}
template<class R> R ieee_log1p(R x) {
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (x == R{0}) return x;
    const R ax = std::fabs(x);
    if (ax < std::numeric_limits<R>::min()) {
        std::feraiseexcept(FE_UNDERFLOW | FE_INEXACT);
        const int r = std::fegetround();
        if (r == FE_DOWNWARD || (x > R{0} && r == FE_TOWARDZERO)) return std::nextafter(x, R{-1});
        return x;
    }
    return std::log1p(x);
}
template<class R> R ieee_erf(R x) {
    if constexpr (sizeof(R) == 4) {
        if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
        if (x == R{0}) return x;
        if (std::isinf(x)) return std::copysign(R{1}, x);
        const int saved_round = std::fegetround();
        std::fesetround(FE_TONEAREST);
        const volatile double vd = std::erf(static_cast<double>(x));
        std::feclearexcept(FE_ALL_EXCEPT);
        std::fesetround(saved_round);
        const double d = vd;
        const volatile float vf = static_cast<float>(d);
        const float f = vf;
        std::feraiseexcept(FE_INEXACT | (std::fabs(f) < std::numeric_limits<float>::min() ? FE_UNDERFLOW : 0));
        return f;
    } else {
        return std::erf(x);
    }
}
template<class R> R ieee_tgamma(R x) {
    if constexpr (sizeof(R) == 4) {
        if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
        if (x == R{0}) { std::feraiseexcept(FE_DIVBYZERO); return std::copysign(std::numeric_limits<R>::infinity(), x); }
        if (std::isinf(x)) {
            if (x > R{0}) return x;
            std::feraiseexcept(FE_INVALID);
            return std::numeric_limits<R>::quiet_NaN();
        }
        if (x < R{0} && std::floor(x) == x) {
            std::feraiseexcept(FE_INVALID);
            return std::numeric_limits<R>::quiet_NaN();
        }
        const int saved_round = std::fegetround();
        std::fesetround(FE_TONEAREST);
        const volatile double vd = std::tgamma(static_cast<double>(x));
        std::feclearexcept(FE_ALL_EXCEPT);
        std::fesetround(saved_round);
        const double d = vd;
        if (d == 0.0) {
            std::feraiseexcept(FE_UNDERFLOW | FE_INEXACT);
            return std::copysign(R{0}, static_cast<float>(d));
        }
        if (std::isinf(d)) {
            std::feraiseexcept(FE_OVERFLOW | FE_INEXACT);
            const float inf = std::copysign(std::numeric_limits<float>::infinity(), static_cast<float>(d));
            if (saved_round == FE_TOWARDZERO || (inf > 0 && saved_round == FE_DOWNWARD) || (inf < 0 && saved_round == FE_UPWARD))
                return std::copysign(std::numeric_limits<float>::max(), inf);
            return inf;
        }
        const volatile float vf = static_cast<float>(d);
        const float f = vf;
        const bool exact_small_int = x > R{0} && std::floor(x) == x && static_cast<double>(f) == d;
        if (!exact_small_int) {
            std::feraiseexcept(FE_INEXACT);
            if (std::fabs(f) < std::numeric_limits<float>::min()) std::feraiseexcept(FE_UNDERFLOW);
            if (std::isinf(f)) std::feraiseexcept(FE_OVERFLOW);
        }
        return f;
    } else {
        return std::tgamma(x);
    }
}
template<class R> R ieee_fmod(R x, R y) {
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (std::isnan(y)) return is_snan(y) ? quiet_snan(y) : y;
    if (std::isinf(x) || y == R{0}) { std::feraiseexcept(FE_INVALID); return std::numeric_limits<R>::quiet_NaN(); }
    const R r = std::fmod(x, y);
    return r == R{0} ? std::copysign(R{0}, x) : r;
}
template<class R> R ieee_logb(R x) {
    if (x == R{0}) { std::feraiseexcept(FE_DIVBYZERO); return -std::numeric_limits<R>::infinity(); }
    if (std::isinf(x)) return std::numeric_limits<R>::infinity();
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    return std::logb(x);
}
template<class R> std::int32_t ieee_ilogb(R x) {
    if (x == R{0} || std::isnan(x)) { std::feraiseexcept(FE_INVALID); return INT32_MIN; }
    if (std::isinf(x)) { std::feraiseexcept(FE_INVALID); return INT32_MAX; }
    return std::ilogb(x);
}
template<class R> R ieee_hypot(R x, R y) {
    if (std::isinf(x) || std::isinf(y)) {
        if (is_snan(x) || is_snan(y)) std::feraiseexcept(FE_INVALID);
        return std::numeric_limits<R>::infinity();
    }
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (std::isnan(y)) return is_snan(y) ? quiet_snan(y) : y;
    return std::hypot(x, y);
}
template<class R> R ieee_remainder(R x, R y) {
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (std::isnan(y)) return is_snan(y) ? quiet_snan(y) : y;
    if (std::isinf(x) || y == R{0}) { std::feraiseexcept(FE_INVALID); return std::numeric_limits<R>::quiet_NaN(); }
    return std::remainder(x, y);
}
template<class R> R ieee_fma(R x, R y, R z) {
    // Classify before any host FP comparison or fma call: some Windows
    // implementations raise INVALID for zero times a quiet NaN. Darwin's
    // FMADD checks signaling operands first, in addend, x, y order.
    using U = std::conditional_t<sizeof(R) == 4, std::uint32_t, std::uint64_t>;
    constexpr auto inf = std::bit_cast<U>(std::numeric_limits<R>::infinity());
    const auto magnitude = [](R v) { return std::bit_cast<U>(v) & (std::numeric_limits<U>::max() >> 1); };
    const auto a = magnitude(x), b = magnitude(y), c = magnitude(z);
    if (a < inf && b < inf && c < inf) return std::fma(x, y, z);
    if (is_snan(z)) return quiet_snan(z);
    if (is_snan(x)) return quiet_snan(x);
    if (is_snan(y)) return quiet_snan(y);
    if ((a == inf && !b) || (!a && b == inf)) {
        std::feraiseexcept(FE_INVALID);
        return std::numeric_limits<R>::quiet_NaN();
    }
    if (c > inf) return z;
    if (a > inf) return x;
    if (b > inf) return y;
    return std::fma(x, y, z);
}
template<class R> R ieee_scalbn(R x, std::int64_t n) {
    if (!std::isfinite(x) || x == R{0} || n == 0) return is_snan(x) ? quiet_snan(x) : x;
    if constexpr (sizeof(R) == 4) {
        if (n > 127) {
            x *= 0x1p127f;
            n -= 127;
            if (n > 127) {
                x *= 0x1p127f;
                n -= 127;
                if (n > 127) n = 127;
            }
        } else if (n < -126) {
            x *= 0x1p-102f;
            n += 102;
            if (n < -126) {
                x *= 0x1p-102f;
                n += 102;
                if (n < -126) n = -126;
            }
        }
        return x * std::bit_cast<float>(static_cast<std::uint32_t>(n + 127) << 23);
    } else {
        if (n > 1023) {
            x *= 0x1p1023;
            n -= 1023;
            if (n > 1023) {
                x *= 0x1p1023;
                n -= 1023;
                if (n > 1023) n = 1023;
            }
        } else if (n < -1022) {
            x *= 0x1p-969;
            n += 969;
            if (n < -1022) {
                x *= 0x1p-969;
                n += 969;
                if (n < -1022) n = -1022;
            }
        }
        return x * std::bit_cast<double>(static_cast<std::uint64_t>(n + 1023) << 52);
    }
}
// signgam: the int lgamma, lgammaf and lgammal store Γ's sign in (math.h).
template<class R> void install_precision(ProcessContext& context, std::string suffix, std::uint64_t signgam) {
    const auto install = [&](std::string name, transmute::GuestCallHandler handler) {
        static_cast<void>(context.install_function("_" + name + suffix,
            [&context, operation = name, handler = std::move(handler)](auto& s, auto& m) {
                const auto first = argument<R>(s, 0), second = argument<R>(s, 1);
                std::uint32_t status{}; int error{};
                { FloatingEnvironment environment(s.fpcr); handler(s, m); status = environment.status(); error = errno; }
                if (error == EDOM) status |= 1;
                if (error == ERANGE) {
                    const bool pole = ((operation == "log" || operation == "log2" || operation == "log10" || operation == "logb") && first == R{}) ||
                        (operation == "log1p" && first == R{-1}) || (operation == "atanh" && std::abs(first) == R{1}) ||
                        (operation == "pow" && first == R{} && second < R{});
                    if (pole) status |= 2;
                    else status |= std::isinf(argument<R>(s, 0)) ? 20U : 24U;
                }
                merge_status(s, status);
                if (error == EDOM) context.set_errno(33); else if (error == ERANGE) context.set_errno(34);
            }));
    };
    const std::pair<const char*, R(*)(R)> unary[]{
        {"sqrt",std::sqrt},{"sin",std::sin},{"cos",std::cos},{"tan",std::tan},{"asin",std::asin},{"acos",std::acos},
        {"atan",ieee_atan<R>},{"exp",std::exp},{"log",ieee_log<R>},{"log10",ieee_log10<R>},{"floor",std::floor},{"ceil",std::ceil},
        {"fabs",std::fabs},{"exp2",ieee_exp2<R>},{"acosh",std::acosh},{"asinh",ieee_asinh<R>},{"atanh",std::atanh},{"cbrt",std::cbrt},
        {"cosh",std::cosh},{"erf",ieee_erf<R>},{"erfc",std::erfc},{"expm1",std::expm1},{"log1p",ieee_log1p<R>},{"log2",ieee_log2<R>},
        {"sinh",std::sinh},{"tanh",std::tanh},{"trunc",std::trunc},{"logb",ieee_logb<R>},{"round",std::round},
        {"__exp10",[](R value) { return std::pow(R{10}, value); }}}; // ___exp10 and ___exp10f
    for (const auto& [name, function] : unary) install(name, [function](auto& s, auto&) { result(s, function(argument<R>(s, 0))); });
    install("lgamma", [signgam](auto& s, auto& m) {
        const auto x = argument<R>(s, 0);
        m.write32(signgam, static_cast<std::uint32_t>(gamma_sign(x)));
        result(s, std::lgamma(x));
    });
    const std::pair<const char*, R(*)(R,R)> binary[]{
        {"pow",ieee_pow<R>},{"atan2",ieee_atan2<R>},{"fmod",ieee_fmod<R>},{"hypot",ieee_hypot<R>},{"copysign",std::copysign},{"nextafter",std::nextafter}};
    for (const auto& [name, function] : binary) install(name, [function](auto& s, auto&) { result(s, function(argument<R>(s, 0), argument<R>(s, 1))); });
    install("frexp", [](auto& s, auto& m) { int exponent{}; const auto value = std::frexp(argument<R>(s, 0), &exponent); m.write32(s.x[0], static_cast<std::uint32_t>(exponent)); result(s, value); });
    install("ldexp", [](auto& s, auto&) { result(s, ieee_scalbn<R>(argument<R>(s, 0), static_cast<std::int32_t>(s.x[0]))); });
    install("scalbn", [](auto& s, auto&) { result(s, ieee_scalbn<R>(argument<R>(s, 0), static_cast<std::int32_t>(s.x[0]))); });
    install("modf", [](auto& s, auto& m) {
        R whole{}; const auto value = std::modf(argument<R>(s, 0), &whole);
        if constexpr (sizeof(R) == 4) m.write32(s.x[0], std::bit_cast<std::uint32_t>(whole)); else m.write64(s.x[0], std::bit_cast<std::uint64_t>(whole));
        result(s, value);
    });
    install("rint", [](auto& s, auto&) {
        const auto input = argument<R>(s, 0), value = rounded(input, (s.fpcr >> 22) & 3);
        if (std::isfinite(input) && input != value) s.fpsr |= 16;
        result(s, value);
    });
    install("cabs", [](auto& s, auto&) { result(s, std::abs(complex_argument<R>(s))); });
    install("carg", [](auto& s, auto&) { result(s, std::arg(complex_argument<R>(s))); });
    install("cacos", [](auto& s, auto&) { complex_result(s, std::acos(complex_argument<R>(s))); });
    install("cacosh", [](auto& s, auto&) { complex_result(s, std::acosh(complex_argument<R>(s))); });
    install("casin", [](auto& s, auto&) { complex_result(s, std::asin(complex_argument<R>(s))); });
    install("casinh", [](auto& s, auto&) { complex_result(s, std::asinh(complex_argument<R>(s))); });
    install("catan", [](auto& s, auto&) { complex_result(s, std::atan(complex_argument<R>(s))); });
    install("catanh", [](auto& s, auto&) { complex_result(s, std::atanh(complex_argument<R>(s))); });
    install("ccos", [](auto& s, auto&) { complex_result(s, std::cos(complex_argument<R>(s))); });
    install("ccosh", [](auto& s, auto&) { complex_result(s, std::cosh(complex_argument<R>(s))); });
    install("cexp", [](auto& s, auto&) { complex_result(s, std::exp(complex_argument<R>(s))); });
    install("clog", [](auto& s, auto&) { complex_result(s, std::log(complex_argument<R>(s))); });
    install("cpow", [](auto& s, auto&) { complex_result(s, std::pow(complex_argument<R>(s), complex_argument<R>(s, 2))); });
    install("csin", [](auto& s, auto&) { complex_result(s, std::sin(complex_argument<R>(s))); });
    install("csinh", [](auto& s, auto&) { complex_result(s, std::sinh(complex_argument<R>(s))); });
    install("csqrt", [](auto& s, auto&) { complex_result(s, std::sqrt(complex_argument<R>(s))); });
    install("ctan", [](auto& s, auto&) { complex_result(s, std::tan(complex_argument<R>(s))); });
    install("ctanh", [](auto& s, auto&) { complex_result(s, std::tanh(complex_argument<R>(s))); });
}
struct Wide { std::uint64_t low{}, high{}; };
bool greater_equal(Wide left, Wide right) { return left.high > right.high || (left.high == right.high && left.low >= right.low); }
Wide subtract(Wide left, Wide right) { return {left.low - right.low, left.high - right.high - (left.low < right.low ? 1ULL : 0ULL)}; }
std::uint32_t exception_status(std::uint32_t flags) { return (flags & 0x9fU) | ((flags & 32U) ? 128U : 0U); }
std::uint32_t exception_flags(std::uint32_t status) { return (status & 0x9fU) | ((status & 128U) ? 32U : 0U); }
} // namespace

transmute::GuestCallHandler numeric_floating_handler(transmute::GuestCallHandler handler);
namespace {

template <class R, bool IsMax>
R ieee_fminmax(R a, R b) noexcept {
    using U = std::conditional_t<sizeof(R) == 4, std::uint32_t, std::uint64_t>;
    constexpr U kExpMask = sizeof(R) == 4 ? 0x7f800000u : 0x7ff0000000000000ull;
    constexpr U kSignBit = sizeof(R) == 4 ? 0x80000000u : 0x8000000000000000ull;
    constexpr U kQuietBit = sizeof(R) == 4 ? 0x00400000u : 0x0008000000000000ull;
    const U ba = std::bit_cast<U>(a), bb = std::bit_cast<U>(b);
    const bool na = (ba & ~kSignBit) > kExpMask;
    const bool nb = (bb & ~kSignBit) > kExpMask;
    if (na || nb) {
        if ((na && !(ba & kQuietBit)) || (nb && !(bb & kQuietBit))) std::feraiseexcept(FE_INVALID);
        if (na && nb) return std::bit_cast<R>(ba | kQuietBit);
        return na ? b : a;
    }
    if (((ba | bb) & ~kSignBit) == 0) return std::bit_cast<R>(IsMax ? (ba & bb) : (ba | bb));
    return IsMax ? (a > b ? a : b) : (a < b ? a : b);
}

// The rest of C99/POSIX libm and Darwin's extensions: rounding to integers (lround, llround,
// lrint, llrint, nearbyint), fmax/fmin/fdim/fma, tgamma, lgamma_r, remquo, remainder, ilogb,
// scalbln, nan, nexttoward (long double is binary64 on Apple arm64, so *l is double), the
// Bessel functions, BSD's gamma/significand/drem/finite, __sinpi/__cospi/__tanpi and
// __sincospi_stret, fegetexceptflag/fesetexceptflag, and the complex conj/cproj/creal/cimag.
// Every name is installed only where no provider exports it yet (some float forms already exist).
template<class R> void install_precision_extra(ProcessContext& context, const std::string& suffix) {
    // Only _nan/_nanf stay fill-only for leftovers; _nearbyintf/_fmaf/_remainder/_remainderf/_ilogbf
    // are installed here so they execute inside FloatingEnvironment with exact IEEE exception flags.
    static const std::array<std::string_view, 2> owned_elsewhere{"_nanf", "_nan"};
    const auto missing = [&](const std::string& name) {
        const auto symbol = "_" + name + suffix;
        return std::find(owned_elsewhere.begin(), owned_elsewhere.end(), symbol) == owned_elsewhere.end() &&
            !context.resolve("/usr/lib/libSystem.B.dylib", symbol);
    };
    const auto install = [&](const std::string& name, transmute::GuestCallHandler handler) {
        if (missing(name)) static_cast<void>(context.install_function("_" + name + suffix, numeric_floating_handler(std::move(handler))));
    };
    const auto integer = [](std::int64_t value) { return static_cast<std::uint64_t>(value); };
    // Rounding to long / long long: the current mode (lrint, llrint) or half away from zero (lround, llround).
    install("lround", [integer](auto& s, auto&) { s.x[0] = integer(std::llround(argument<R>(s, 0))); });
    install("llround", [integer](auto& s, auto&) { s.x[0] = integer(std::llround(argument<R>(s, 0))); });
    install("lrint", [integer](auto& s, auto&) { s.x[0] = integer(std::llrint(argument<R>(s, 0))); });
    install("llrint", [integer](auto& s, auto&) { s.x[0] = integer(std::llrint(argument<R>(s, 0))); });
    install("nearbyint", [](auto& s, auto&) { result(s, std::nearbyint(argument<R>(s, 0))); });
    install("fmax", [](auto& s, auto&) { result(s, ieee_fminmax<R, true>(argument<R>(s, 0), argument<R>(s, 1))); });
    install("fmin", [](auto& s, auto&) { result(s, ieee_fminmax<R, false>(argument<R>(s, 0), argument<R>(s, 1))); });
    install("fdim", [](auto& s, auto&) { result(s, std::fdim(argument<R>(s, 0), argument<R>(s, 1))); });
    install("fma", [](auto& s, auto&) { result(s, ieee_fma<R>(argument<R>(s, 0), argument<R>(s, 1), argument<R>(s, 2))); });
    install("tgamma", [](auto& s, auto&) { result(s, ieee_tgamma<R>(argument<R>(s, 0))); });
    install("remainder", [](auto& s, auto&) { result(s, ieee_remainder<R>(argument<R>(s, 0), argument<R>(s, 1))); });
    // remquo(x, y, int* quo): the low bits of the quotient with its sign.
    install("remquo", [](auto& s, auto& m) {
        int quotient{};
        const auto value = std::remquo(argument<R>(s, 0), argument<R>(s, 1), &quotient);
        if (s.x[0]) m.write32(s.x[0], static_cast<std::uint32_t>(quotient));
        result(s, value);
    });
    install("ilogb", [](auto& s, auto&) { s.x[0] = static_cast<std::uint32_t>(ieee_ilogb<R>(argument<R>(s, 0))); });
    install("scalbln", [](auto& s, auto&) { result(s, ieee_scalbn<R>(argument<R>(s, 0), static_cast<std::int64_t>(s.x[0]))); });
    install("nexttoward", [](auto& s, auto&) {
        if constexpr (sizeof(R) == 4) result(s, static_cast<R>(std::nexttoward(argument<R>(s, 0), static_cast<long double>(argument<double>(s, 1)))));
        else result(s, std::nextafter(argument<R>(s, 0), argument<R>(s, 1)));
    });
    // lgamma_r(x, int* signgamp): ln|Γ(x)| and Γ's sign (negative for x in (-2k-1, -2k)).
    if (const auto name = "_lgamma" + suffix + "_r"; !context.resolve("/usr/lib/libSystem.B.dylib", name))
        static_cast<void>(context.install_function(name, numeric_floating_handler([](auto& s, auto& m) {
            const auto x = argument<R>(s, 0);
            if (s.x[0]) m.write32(s.x[0], static_cast<std::uint32_t>(gamma_sign(x)));
            result(s, std::lgamma(x));
        })));
    // nan(const char* tag): a quiet NaN (the tag's payload is not encoded).
    install("nan", [](auto& s, auto&) { result(s, std::numeric_limits<R>::quiet_NaN()); });
}

template<class R> R sin_pi(R x) {
    if (!std::isfinite(x)) return std::numeric_limits<R>::quiet_NaN();
    const auto r = std::remainder(x, R{2});   // in [-1, 1]
    if (r == R{} || std::fabs(r) == R{1}) return std::copysign(R{}, x);
    if (std::fabs(r) == R{0.5}) return std::copysign(R{1}, r);
    return static_cast<R>(std::sin(static_cast<long double>(r) * 3.14159265358979323846264338327950288L));
}
template<class R> R cos_pi(R x) {
    if (!std::isfinite(x)) return std::numeric_limits<R>::quiet_NaN();
    const auto r = std::fabs(std::remainder(x, R{2}));
    if (r == R{0.5}) return R{};
    if (r == R{}) return R{1};
    if (r == R{1}) return R{-1};
    return static_cast<R>(std::cos(static_cast<long double>(r) * 3.14159265358979323846264338327950288L));
}

// TwoSum keeps the low part even when the addends nearly cancel.
void compensated_add(double& value, double& error, double addend) {
    const double sum = value + addend;
    const double delta = sum - value;
    error += (value - (sum - delta)) + (addend - delta);
    value = sum;
}

double bessel_j0(double x) {
    if (std::isnan(x)) return is_snan(x) ? quiet_snan(x) : x;
    if (std::isinf(x)) return 0.0;
    x = std::fabs(x);
    if (x == 0.0) return 1.0;
    if (x < 0x1p-27) {
        // J0(x) = 1 - x^2/4 + ... . Squaring tiny x can spuriously underflow.
        const int mode = std::fegetround();
        std::feraiseexcept(FE_INEXACT);
        return mode == FE_DOWNWARD || mode == FE_TOWARDZERO ? std::nextafter(1.0, 0.0) : 1.0;
    }
    if (x <= 12.0) {
        // Evaluate sum(z^k / (k!)^2) backwards. Retain the rounding residuals
        // of z and of each multiply, divide and add near the first few zeros.
        // At x = 12 the first term omitted after k = 40 is below 6e-36.
        const double half = 0.5 * x;
        const double z = -half * half, dz = std::fma(-half, half, -z);
        double sum = 1.0, error = 0.0, tail = 0.0;
        for (int k = x <= 1.0 ? 16 : 40; k > 0; --k) {
            const double divisor = k * k;
            const double product = sum * z;
            double residual = std::fma(sum, z, -product);
            tail = tail * z + error * dz;
            // J0 can be ~1e-16 when individual series terms exceed 100.
            // Retain a third component to avoid losing the last result bits.
            const auto add_product = [&](double a, double b) {
                const double part = a * b;
                tail += std::fma(a, b, -part);
                compensated_add(residual, tail, part);
            };
            add_product(error, z);
            add_product(sum, dz);
            const double term = product / divisor;
            compensated_add(residual, tail, std::fma(-term, divisor, product));
            const double correction = residual / divisor;
            tail = (std::fma(-correction, divisor, residual) + tail) / divisor;
            sum = 1.0 + term;
            error = std::fabs(term) <= 1.0 ? (1.0 - sum) + term : (term - sum) + 1.0;
            compensated_add(error, tail, correction);
        }
        compensated_add(sum, tail, error);
        return sum + tail;
    }
    if (x >= 0x1p1023) {
        // Here 2*x overflows. Reduce x + pi/4 in turns before taking the sine
        // so near-opposite sin(x) and cos(x) do not cancel. Every x in this
        // binade is m * 2^971. These are successive binary64 parts of the
        // fractional part of 2^971 / (2*pi).
        constexpr double hi = 0x1.3dd63f5f2f8bep-2, mid = -0x1.85f18c10eb5aep-56, lo = 0x1.7535fdafd88fcp-110;
        const double m = x * 0x1p-971;
        const double product = m * hi, correction = m * mid;
        double turns = std::remainder(product, 1.0) + 0.125, error = 0.0;
        compensated_add(turns, error, std::fma(m, hi, -product));
        compensated_add(turns, error, correction);
        error += std::fma(m, mid, -correction) + m * lo;
        const int half_turns = static_cast<int>(std::round(2 * turns));
        const double angle = ((turns - 0.5 * half_turns) + error) * (2 * std::numbers::pi);
        const double phase = std::sin(half_turns % 2 ? -angle : angle);
        return (std::numbers::sqrt2 * std::numbers::inv_sqrtpi) * phase / std::sqrt(x);
    }
    if (x >= 0x1p27) {
        // The large-x expansion avoids both pi*x overflow and loss of the
        // phase shift when subtracting pi/4 from a very large argument.
        const double c = std::cos(x), s = std::sin(x);
        double phase = c + s;
        if (std::fabs(phase) < std::fabs(c - s)) phase = std::cos(x + x) / (c - s);
        if (x < 0x1p110) phase += (s - c) / (8 * x);
        return std::numbers::inv_sqrtpi * phase / std::sqrt(x);
    }
    return std::cyl_bessel_j(0.0, x);
}

void install_numeric_extra(ProcessContext& context) {
    install_precision_extra<float>(context, "f"); install_precision_extra<double>(context, ""); install_precision_extra<double>(context, "l");
    const auto missing = [&](std::string_view name) { return !context.resolve("/usr/lib/libSystem.B.dylib", name); };
    const auto install = [&](std::string name, transmute::GuestCallHandler handler) {
        if (missing(name)) static_cast<void>(context.install_function(std::move(name), numeric_floating_handler(std::move(handler))));
    };
    // Bessel functions of the first (j) and second (y) kind; y of x < 0 is NaN (invalid), of 0 is -inf.
    const auto bessel_j = [](unsigned order, double x) {
        if (order == 0) return bessel_j0(x);
        const auto value = std::cyl_bessel_j(static_cast<double>(order), std::fabs(x));
        return (x < 0 && (order & 1)) ? -value : value;
    };
    const auto bessel_y = [](unsigned order, double x) {
        if (std::isnan(x) || x < 0) return std::numeric_limits<double>::quiet_NaN();
        if (x == 0) return -std::numeric_limits<double>::infinity();
        return std::cyl_neumann(static_cast<double>(order), x);
    };
    install("_j0", [bessel_j](auto& s, auto&) { result(s, bessel_j(0, argument<double>(s, 0))); });
    install("_j1", [bessel_j](auto& s, auto&) { result(s, bessel_j(1, argument<double>(s, 0))); });
    install("_jn", [bessel_j](auto& s, auto&) {
        const auto order = static_cast<std::int32_t>(s.x[0]);
        const auto value = bessel_j(static_cast<unsigned>(std::abs(order)), argument<double>(s, 0));
        result(s, (order < 0 && (std::abs(order) & 1)) ? -value : value);
    });
    install("_y0", [bessel_y](auto& s, auto&) { result(s, bessel_y(0, argument<double>(s, 0))); });
    install("_y1", [bessel_y](auto& s, auto&) { result(s, bessel_y(1, argument<double>(s, 0))); });
    install("_yn", [bessel_y](auto& s, auto&) {
        const auto order = static_cast<std::int32_t>(s.x[0]);
        const auto value = bessel_y(static_cast<unsigned>(std::abs(order)), argument<double>(s, 0));
        result(s, (order < 0 && (std::abs(order) & 1)) ? -value : value);
    });
    // BSD: gamma is lgamma, drem is remainder, significand(x) is x scaled into [1, 2), finite is isfinite.
    install("_gamma", [](auto& s, auto&) { result(s, std::lgamma(argument<double>(s, 0))); });
    install("_drem", [](auto& s, auto&) { result(s, std::remainder(argument<double>(s, 0), argument<double>(s, 1))); });
    install("_significand", [](auto& s, auto&) {
        const auto x = argument<double>(s, 0);
        result(s, (x == 0 || !std::isfinite(x)) ? x : std::scalbn(x, -std::ilogb(x)));
    });
    install("_finite", [](auto& s, auto&) { s.x[0] = std::isfinite(argument<double>(s, 0)) ? 1 : 0; });
    // sin(πx), cos(πx), tan(πx), exact at integers and half-integers.
    install("___sinpi", [](auto& s, auto&) { result(s, sin_pi(argument<double>(s, 0))); });
    install("___sinpif", [](auto& s, auto&) { result(s, sin_pi(argument<float>(s, 0))); });
    install("___cospi", [](auto& s, auto&) { result(s, cos_pi(argument<double>(s, 0))); });
    install("___cospif", [](auto& s, auto&) { result(s, cos_pi(argument<float>(s, 0))); });
    install("___tanpi", [](auto& s, auto&) { const auto x = argument<double>(s, 0); result(s, sin_pi(x) / cos_pi(x)); });
    install("___tanpif", [](auto& s, auto&) { const auto x = argument<float>(s, 0); result(s, sin_pi(x) / cos_pi(x)); });
    install("___sincospi_stret", [](auto& s, auto&) { const auto x = argument<double>(s, 0); result(s, sin_pi(x)); result(s, cos_pi(x), 1); });
    install("___sincospif_stret", [](auto& s, auto&) { const auto x = argument<float>(s, 0); result(s, sin_pi(x)); result(s, cos_pi(x), 1); });
    if (missing("___fpclassifyl"))
        if (const auto found = context.resolve("/usr/lib/libSystem.B.dylib", "___fpclassifyd"))
            context.install_export("/usr/lib/libSystem.B.dylib", "___fpclassifyl", *found);
    // fegetexceptflag(fexcept_t* flagp, int excepts) / fesetexceptflag(const fexcept_t*, int):
    // fexcept_t (16 bits) holds Darwin's exception bits; setting them raises no trap.
    if (missing("_fegetexceptflag"))
        static_cast<void>(context.install_function("_fegetexceptflag", [](auto& s, auto& m) {
            const auto flags = exception_flags(s.fpsr) & static_cast<std::uint32_t>(s.x[1]);
            m.write8(s.x[0], static_cast<std::uint8_t>(flags)); m.write8(s.x[0] + 1, static_cast<std::uint8_t>(flags >> 8));
            s.x[0] = 0;
        }));
    if (missing("_fesetexceptflag"))
        static_cast<void>(context.install_function("_fesetexceptflag", [](auto& s, auto& m) {
            const auto excepts = static_cast<std::uint32_t>(s.x[1]);
            const auto flags = (static_cast<std::uint32_t>(m.read8(s.x[0])) | static_cast<std::uint32_t>(m.read8(s.x[0] + 1)) << 8) & excepts;
            s.fpsr = (s.fpsr & ~exception_status(excepts)) | exception_status(flags);
            s.x[0] = 0;
        }));
    // conj, cproj (an infinite part projects to (+inf, ±0)), creal, cimag.
    install("_conj", [](auto& s, auto&) { complex_result(s, std::conj(complex_argument<double>(s))); });
    install("_conjf", [](auto& s, auto&) { complex_result(s, std::conj(complex_argument<float>(s))); });
    install("_cproj", [](auto& s, auto&) { complex_result(s, std::proj(complex_argument<double>(s))); });
    install("_cprojf", [](auto& s, auto&) { complex_result(s, std::proj(complex_argument<float>(s))); });
    install("_creal", [](auto& s, auto&) { result(s, complex_argument<double>(s).real()); });
    install("_crealf", [](auto& s, auto&) { result(s, complex_argument<float>(s).real()); });
    install("_cimag", [](auto& s, auto&) { result(s, complex_argument<double>(s).imag()); });
    install("_cimagf", [](auto& s, auto&) { result(s, complex_argument<float>(s).imag()); });
}

} // namespace

transmute::GuestCallHandler numeric_floating_handler(transmute::GuestCallHandler handler) {
    return [handler = std::move(handler)](auto& state, auto& memory) {
        std::uint32_t status{};
        { FloatingEnvironment environment(state.fpcr); handler(state, memory); status = environment.status(); }
        merge_status(state, status);
    };
}

void install_darwin_numeric_math(ProcessContext& context) {
    const auto signgam = context.allocate_guest(4);
    context.install_export("/usr/lib/libSystem.B.dylib", "_signgam", {signgam, ExportKind::data});
    install_precision<float>(context, "f", signgam); install_precision<double>(context, "", signgam);
    install_precision<double>(context, "l", signgam);
    static_cast<void>(context.install_function("___sincosf_stret", numeric_floating_handler([](auto& s, auto&) {
        const auto input = argument<float>(s, 0); result(s, std::sin(input)); result(s, std::cos(input), 1);
    })));
    static_cast<void>(context.install_function("___sincos_stret", numeric_floating_handler([](auto& s, auto&) {
        const auto input = argument<double>(s, 0); result(s, std::sin(input)); result(s, std::cos(input), 1);
    })));
    // Darwin's five C exception bits have the same positions as AArch64 FPSR;
    // its FE_FLUSHTOZERO bit 5 maps to the architecture's input-denormal bit 7.
    // Operate on the calling guest CPU, not on the host thread's FP environment.
    static_cast<void>(context.install_function("_feclearexcept", [](auto& s, auto&) { s.fpsr &= ~exception_status(static_cast<std::uint32_t>(s.x[0])); s.x[0] = 0; }));
    static_cast<void>(context.install_function("_feraiseexcept", [](auto& s, auto&) {
        const auto status = exception_status(static_cast<std::uint32_t>(s.x[0]));
        if ((status << 8) & s.fpcr) throw std::runtime_error("Alchemy numeric: enabled floating-point exception trap requires guest signal delivery");
        s.fpsr |= status; s.x[0] = 0;
    }));
    static_cast<void>(context.install_function("_fetestexcept", [](auto& s, auto&) { s.x[0] &= exception_flags(s.fpsr); }));
    // Darwin arm64 fenv_t is {uint64 __fpsr; uint64 __fpcr}; FE_DFL_ENV is the zeroed _FE_DFL_ENV.
    const auto default_environment = context.allocate_guest(16);
    context.calling_engine().write64(default_environment, 0); context.calling_engine().write64(default_environment + 8, 0);
    context.install_export("/usr/lib/libSystem.B.dylib", "__FE_DFL_ENV", {default_environment, ExportKind::data});
    static_cast<void>(context.install_function("_fegetenv", [](auto& s, auto& m) {
        m.write64(s.x[0], s.fpsr); m.write64(s.x[0] + 8, s.fpcr); s.x[0] = 0;
    }));
    static_cast<void>(context.install_function("_fesetenv", [](auto& s, auto& m) {
        s.fpsr = static_cast<std::uint32_t>(m.read64(s.x[0])); s.fpcr = static_cast<std::uint32_t>(m.read64(s.x[0] + 8)); s.x[0] = 0;
    }));
    static_cast<void>(context.install_function("_feholdexcept", [](auto& s, auto& m) {
        // Save, clear the flags and disable every trap enable (FPCR bits 8-12 and 15).
        m.write64(s.x[0], s.fpsr); m.write64(s.x[0] + 8, s.fpcr);
        s.fpsr &= ~0x9fU; s.fpcr &= ~0x9f00U; s.x[0] = 0;
    }));
    static_cast<void>(context.install_function("_feupdateenv", [](auto& s, auto& m) {
        const auto raised = s.fpsr & 0x9fU;
        s.fpsr = static_cast<std::uint32_t>(m.read64(s.x[0])); s.fpcr = static_cast<std::uint32_t>(m.read64(s.x[0] + 8));
        if ((raised << 8) & s.fpcr) throw std::runtime_error("Alchemy numeric: enabled floating-point exception trap requires guest signal delivery");
        s.fpsr |= raised; s.x[0] = 0;
    }));
    static_cast<void>(context.install_function("_fegetround", [](auto& s, auto&) { s.x[0] = s.fpcr & 0x00c00000U; }));
    static_cast<void>(context.install_function("_fesetround", [](auto& s, auto&) {
        if (s.x[0] & ~0x00c00000ULL) { s.x[0] = 1; return; }
        s.fpcr = (s.fpcr & ~0x00c00000U) | static_cast<std::uint32_t>(s.x[0]); s.x[0] = 0;
    }));
    // nexttoward's long double direction is binary64 on Apple arm64.
    static_cast<void>(context.install_function("_nexttowardf", numeric_floating_handler([](auto& s, auto&) {
        result(s, static_cast<float>(std::nexttoward(argument<float>(s, 0), static_cast<long double>(argument<double>(s, 1)))));
    })));
    static_cast<void>(context.install_function("_nexttoward", numeric_floating_handler([](auto& s, auto&) {
        result(s, std::nextafter(argument<double>(s, 0), argument<double>(s, 1)));
    })));
    // Classification helpers behind <math.h> macros: FP_NAN 1, FP_INFINITE 2, FP_ZERO 3, FP_NORMAL 4, FP_SUBNORMAL 5.
    const auto classify = [](auto value) -> std::uint64_t {
        switch (std::fpclassify(value)) { case FP_NAN: return 1; case FP_INFINITE: return 2; case FP_ZERO: return 3; case FP_SUBNORMAL: return 5; default: return 4; }
    };
    for (const auto suffix : {"d", "f"}) {
        const bool single = std::string_view(suffix) == "f";
        const auto value = [single](const transmute::CpuState& s) { return single ? static_cast<double>(argument<float>(s, 0)) : argument<double>(s, 0); };
        static_cast<void>(context.install_function(std::string("___fpclassify") + suffix, [value, classify, single](auto& s, auto&) {
            s.x[0] = single ? classify(argument<float>(s, 0)) : classify(value(s));
        }));
        static_cast<void>(context.install_function(std::string("___isfinite") + suffix, [value](auto& s, auto&) { s.x[0] = std::isfinite(value(s)) ? 1 : 0; }));
        static_cast<void>(context.install_function(std::string("___isinf") + suffix, [value](auto& s, auto&) { s.x[0] = std::isinf(value(s)) ? 1 : 0; }));
        static_cast<void>(context.install_function(std::string("___isnan") + suffix, [value](auto& s, auto&) { s.x[0] = std::isnan(value(s)) ? 1 : 0; }));
        static_cast<void>(context.install_function(std::string("___isnormal") + suffix, [single](auto& s, auto&) {
            s.x[0] = (single ? std::isnormal(argument<float>(s, 0)) : std::isnormal(argument<double>(s, 0))) ? 1 : 0;
        }));
        static_cast<void>(context.install_function(std::string("___signbit") + suffix, [value](auto& s, auto&) { s.x[0] = std::signbit(value(s)) ? 1 : 0; }));
    }
    static_cast<void>(context.install_function("___udivti3", [](auto& s, auto&) {
        const Wide numerator{s.x[0], s.x[1]}, denominator{s.x[2], s.x[3]};
        if (!(denominator.low | denominator.high)) throw std::runtime_error("Alchemy numeric: unsigned 128-bit division by zero");
        Wide remainder{}, quotient{};
        for (unsigned bit = 128; bit-- > 0;) {
            const auto carry = remainder.high >> 63;
            remainder.high = (remainder.high << 1) | (remainder.low >> 63);
            remainder.low = (remainder.low << 1) | ((bit < 64 ? numerator.low >> bit : numerator.high >> (bit - 64)) & 1);
            if (carry || greater_equal(remainder, denominator)) {
                remainder = subtract(remainder, denominator);
                if (bit < 64) quotient.low |= 1ULL << bit; else quotient.high |= 1ULL << (bit - 64);
            }
        }
        s.x[0] = quotient.low; s.x[1] = quotient.high;
    }));
    install_numeric_extra(context);
}

} // namespace alchemy
