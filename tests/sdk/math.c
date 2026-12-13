#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdio.h>

_Static_assert(sizeof(fenv_t) == 16 && sizeof(fexcept_t) == 2, "arm64 floating-point environment");
_Static_assert(sizeof(float_t) == 4 && sizeof(double_t) == 8, "arm64 evaluation types");

int main(void) {
    volatile double values[] = {-0.0, DBL_MIN, 0x1p-1074, INFINITY, NAN};
    int i = 0;
    if (fpclassify(values[i++]) != FP_ZERO || i != 1 || !signbit(values[0])) return 1;
    if (!isnormal(values[1]) || fpclassify(values[2]) != FP_SUBNORMAL ||
        !isfinite(values[2]) || !isinf(values[3]) || !isnan(values[4])) return 2;
    if (!isunordered(values[4], values[1]) || islessgreater(values[4], values[0]) ||
        !isgreaterequal(values[1], values[2]) || !isless(values[0], M_PI)) return 3;
    if (math_errhandling != MATH_ERREXCEPT || ilogb(values[0]) != FP_ILOGB0 ||
        ilogb(values[4]) != FP_ILOGBNAN) return 4;

    fenv_t saved;
    fexcept_t flags;
    if (fesetenv(FE_DFL_ENV) || fesetround(FE_DOWNWARD) || feraiseexcept(FE_INVALID) ||
        fegetexceptflag(&flags, FE_ALL_EXCEPT) || feholdexcept(&saved) || fetestexcept(FE_ALL_EXCEPT)) return 5;
    if (fesetround(FE_UPWARD) || feraiseexcept(FE_DIVBYZERO) || feupdateenv(&saved) ||
        fegetround() != FE_DOWNWARD || fetestexcept(FE_ALL_EXCEPT) != (FE_INVALID | FE_DIVBYZERO)) return 6;
    if (fesetexceptflag(&flags, FE_ALL_EXCEPT) || fetestexcept(FE_ALL_EXCEPT) != FE_INVALID ||
        fesetenv(FE_DFL_ENV) || fegetround() != FE_TONEAREST || fetestexcept(FE_ALL_EXCEPT)) return 7;

    if (atan(values[1]) != DBL_MIN || fetestexcept(FE_ALL_EXCEPT) != FE_INEXACT) return 8;
    if (feclearexcept(FE_ALL_EXCEPT) || atan2f(1.0f, 0x1p127f) != 0x1p-127f ||
        fetestexcept(FE_ALL_EXCEPT) != (FE_INEXACT | FE_UNDERFLOW)) return 9;
    if (feclearexcept(FE_ALL_EXCEPT) || !signbit(atan2f(-0x1p-149f, INFINITY)) ||
        fetestexcept(FE_ALL_EXCEPT)) return 10;

    // Both signs of infinity are exact. A finite input near DBL_MAX must not overflow.
    if (j0(-INFINITY) != 0.0 || j0(INFINITY) != 0.0 || fetestexcept(FE_ALL_EXCEPT)) return 11;
    double large = j0(DBL_MAX);
    if (fetestexcept(FE_ALL_EXCEPT) != FE_INEXACT || !(fabs(large + 4.186986849585374e-155) < 1e-169)) return 12;
    if (!(fabs(j0(5.52) + 2.6578369480081305e-5) < 1e-17) || j0(-5.52) != jn(0, 5.52)) return 13;
    // Close to the fourth zero, the terms of the series dwarf the result.
    if (!(fabs(j0(11.791534439014281) + 6.538994895807815e-17) < 1e-30)) return 14;
    if (!(fabs(j0(0x1p27) + 5.721208901980899e-6) < 1e-19)) return 15;
    if (feclearexcept(FE_ALL_EXCEPT) || fesetround(FE_DOWNWARD) ||
        j0(values[2]) != 0x1.fffffffffffffp-1 || fetestexcept(FE_ALL_EXCEPT) != FE_INEXACT ||
        fesetenv(FE_DFL_ENV)) return 16;
    puts("SDK math passed");
    return 0;
}
