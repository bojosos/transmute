#ifndef ALCHEMY_MATH_H
#define ALCHEMY_MATH_H
typedef float float_t;
typedef double double_t;
#define FP_NAN 1
#define FP_INFINITE 2
#define FP_ZERO 3
#define FP_NORMAL 4
#define FP_SUBNORMAL 5
#define FP_ILOGB0 (-2147483647 - 1)
#define FP_ILOGBNAN (-2147483647 - 1)
#ifndef __cplusplus
#define fpclassify(x) __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, (x))
#define isfinite(x) __builtin_isfinite(x)
#define isinf(x) __builtin_isinf(x)
#define isnan(x) __builtin_isnan(x)
#define isnormal(x) __builtin_isnormal(x)
#define signbit(x) __builtin_signbit(x)
#define isgreater(x,y) __builtin_isgreater((x),(y))
#define isgreaterequal(x,y) __builtin_isgreaterequal((x),(y))
#define isless(x,y) __builtin_isless((x),(y))
#define islessequal(x,y) __builtin_islessequal((x),(y))
#define islessgreater(x,y) __builtin_islessgreater((x),(y))
#define isunordered(x,y) __builtin_isunordered((x),(y))
#endif
#define HUGE_VAL __builtin_huge_val()
#define HUGE_VALF __builtin_huge_valf()
#define HUGE_VALL __builtin_huge_vall()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define MATH_ERRNO 1
#define MATH_ERREXCEPT 2
#define math_errhandling (__math_errhandling())
#define M_E        2.71828182845904523536
#define M_LOG2E    1.44269504088896340736
#define M_LOG10E   0.43429448190325182765
#define M_LN2      0.69314718055994530942
#define M_LN10     2.30258509299404568402
#define M_PI       3.14159265358979323846
#define M_PI_2     1.57079632679489661923
#define M_PI_4     0.78539816339744830962
#define M_1_PI     0.31830988618379067154
#define M_2_PI     0.63661977236758134308
#define M_2_SQRTPI 1.12837916709551257390
#define M_SQRT2    1.41421356237309504880
#define M_SQRT1_2  0.70710678118654752440
#ifdef __cplusplus
extern "C" {
#endif
int __math_errhandling(void);
#define ALCHEMY_MATH_UNARY(name) double name(double); float name##f(float); long double name##l(long double);
#define ALCHEMY_MATH_BINARY(name) double name(double, double); float name##f(float, float); long double name##l(long double, long double);
ALCHEMY_MATH_UNARY(acos) ALCHEMY_MATH_UNARY(asin) ALCHEMY_MATH_UNARY(atan)
ALCHEMY_MATH_UNARY(cos) ALCHEMY_MATH_UNARY(sin) ALCHEMY_MATH_UNARY(tan)
ALCHEMY_MATH_UNARY(acosh) ALCHEMY_MATH_UNARY(asinh) ALCHEMY_MATH_UNARY(atanh)
ALCHEMY_MATH_UNARY(cosh) ALCHEMY_MATH_UNARY(sinh) ALCHEMY_MATH_UNARY(tanh)
ALCHEMY_MATH_UNARY(exp) ALCHEMY_MATH_UNARY(exp2) ALCHEMY_MATH_UNARY(expm1)
ALCHEMY_MATH_UNARY(log) ALCHEMY_MATH_UNARY(log10) ALCHEMY_MATH_UNARY(log2) ALCHEMY_MATH_UNARY(log1p)
ALCHEMY_MATH_UNARY(sqrt) ALCHEMY_MATH_UNARY(cbrt) ALCHEMY_MATH_UNARY(ceil) ALCHEMY_MATH_UNARY(floor)
ALCHEMY_MATH_UNARY(fabs) ALCHEMY_MATH_UNARY(trunc) ALCHEMY_MATH_UNARY(round) ALCHEMY_MATH_UNARY(nearbyint) ALCHEMY_MATH_UNARY(rint)
ALCHEMY_MATH_UNARY(erf) ALCHEMY_MATH_UNARY(erfc) ALCHEMY_MATH_UNARY(tgamma) ALCHEMY_MATH_UNARY(lgamma)
ALCHEMY_MATH_BINARY(atan2) ALCHEMY_MATH_BINARY(pow) ALCHEMY_MATH_BINARY(fmod) ALCHEMY_MATH_BINARY(remainder)
ALCHEMY_MATH_BINARY(copysign) ALCHEMY_MATH_BINARY(fdim) ALCHEMY_MATH_BINARY(fmax) ALCHEMY_MATH_BINARY(fmin)
ALCHEMY_MATH_BINARY(hypot) ALCHEMY_MATH_BINARY(nextafter)
double frexp(double, int*); float frexpf(float, int*); long double frexpl(long double, int*);
double ldexp(double, int); float ldexpf(float, int); long double ldexpl(long double, int);
double modf(double, double*); float modff(float, float*); long double modfl(long double, long double*);
double scalbn(double, int); float scalbnf(float, int); long double scalbnl(long double, int);
double scalbln(double, long); float scalblnf(float, long); long double scalblnl(long double, long);
int ilogb(double); int ilogbf(float); int ilogbl(long double);
long lrint(double); long lrintf(float); long lrintl(long double);
long lround(double); long lroundf(float); long lroundl(long double);
long long llrint(double); long long llrintf(float); long long llrintl(long double);
long long llround(double); long long llroundf(float); long long llroundl(long double);
double fma(double, double, double); float fmaf(float, float, float); long double fmal(long double, long double, long double);
double nan(const char*); float nanf(const char*); long double nanl(const char*);
double nexttoward(double, long double); float nexttowardf(float, long double); long double nexttowardl(long double, long double);
double remquo(double, double, int*); float remquof(float, float, int*); long double remquol(long double, long double, int*);
ALCHEMY_MATH_UNARY(logb)
double j0(double); double j1(double); double jn(int, double);
double y0(double); double y1(double); double yn(int, double);
double gamma(double); double significand(double);
double scalb(double, double);
float lgammaf_r(float, int*); double lgamma_r(double, int*); long double lgammal_r(long double, int*);
#undef ALCHEMY_MATH_UNARY
#undef ALCHEMY_MATH_BINARY
#ifdef __cplusplus
}
#endif
#endif
