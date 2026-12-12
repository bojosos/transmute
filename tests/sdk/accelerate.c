#include <Accelerate/Accelerate.h>
#include <math.h>
#include <stdio.h>

_Static_assert(sizeof(vDSP_Stride) == 8 && (vDSP_Stride)-1 < 0 && sizeof(vDSP_Length) == 8, "LP64 strides");
_Static_assert(sizeof(DSPComplex) == 8 && sizeof(DSPDoubleSplitComplex) == 16, "complex layouts");
_Static_assert(sizeof(CBLAS_ORDER) == 4 && sizeof(CBLAS_TRANSPOSE) == 4, "BLAS enums");

static int blas(void) {
    /* A = [1 2 3; 4 5 6], B = [7 8; 9 10; 11 12]. Leave padding untouched. */
    const float a[] = {1, 2, 3, 99, 4, 5, 6, 99};
    const float bt[] = {7, 9, 11, 8, 10, 12};
    float c[] = {1, 2, 90, 3, 4, 91};
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 2, 2, 3, 2, a, 4, bt, 3, -1, c, 3);
    if (c[0] != 115 || c[1] != 126 || c[2] != 90 || c[3] != 275 || c[4] != 304 || c[5] != 91) return 1;
    const double ac[] = {1, 4, 99, 2, 5, 99, 3, 6, 99};
    const double bc[] = {7, 9, 11, 8, 10, 12};
    double cc[] = {NAN, NAN, 90, NAN, NAN, 91};
    cblas_dgemm(CblasColMajor, CblasNoTrans, CblasNoTrans, 2, 2, 3, 1, ac, 3, bc, 3, 0, cc, 3);
    if (cc[0] != 58 || cc[1] != 139 || cc[2] != 90 || cc[3] != 64 || cc[4] != 154 || cc[5] != 91) return 2;
    const double x[] = {2, -1};
    double y[] = {1, 41, 2, 42, 3};
    cblas_dgemv(CblasColMajor, CblasTrans, 2, 3, 1, ac, 3, x, 1, 0, y, -2);
    if (y[0] != 0 || y[1] != 41 || y[2] != -1 || y[3] != 42 || y[4] != -2) return 3;
    if (cblas_ddot(2, x, -1, y + 2, 2) != -3 || cblas_snrm2(2, a + 2, 2) != 5) return 4;
    const DSPDoubleComplex u[] = {{1, 2}, {3, -1}}, v[] = {{2, -1}, {3, 4}};
    DSPDoubleComplex result;
    cblas_zdotc_sub(2, u, 1, v, 1, &result);
    if (result.real != 5 || result.imag != 10) return 5;
    /* Two columns of right hand sides, unit diagonal and an unused upper triangle. */
    const double lower[] = {NAN, NAN, 2, NAN};
    double rhs[] = {3, 5, 13, 21};
    cblas_dtrsm(CblasRowMajor, CblasLeft, CblasLower, CblasNoTrans, CblasUnit, 2, 2, 1, lower, 2, rhs, 2);
    if (rhs[0] != 3 || rhs[1] != 5 || rhs[2] != 7 || rhs[3] != 11) return 19;

    /* Zero factors must discard NaNs in operands the operation doesn't need. */
    const double ignored[] = {NAN, NAN, NAN, NAN, NAN, NAN};
    cblas_daxpy(3, 0, ignored, 1, y, 2);
    if (y[0] != 0 || y[2] != -1 || y[4] != -2) return 6;
    cblas_dgemv(CblasRowMajor, CblasTrans, 2, 3, 0, ignored, 3, x, 1, -3, y, -2);
    if (y[0] != 0 || y[2] != 3 || y[4] != 6 || y[1] != 41 || y[3] != 42) return 7;
    cblas_dgemm(CblasColMajor, CblasNoTrans, CblasNoTrans, 2, 2, 0, NAN, ac, 3, bc, 1, 2, cc, 3);
    if (cc[0] != 116 || cc[1] != 278 || cc[3] != 128 || cc[4] != 308 || cc[5] != 91) return 8;
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, 2, 2, 0, NAN, a, 1, bt, 2, 0, c, 3);
    if (c[0] || c[1] || c[3] || c[4] || c[2] != 90 || c[5] != 91) return 9;
    return 0;
}

static int vectors(void) {
    const float a[] = {1, 99, -3, 99, 6}, b[] = {2, 3, 4};
    float result[] = {0, 7, 0, 8, 0};
    /* vDSP starts at the supplied pointer even when the stride is negative. */
    vDSP_vsub(b, 1, a + 4, -2, result, 2, 3);
    if (result[0] != 4 || result[2] != -6 || result[4] != -3 || result[1] != 7 || result[3] != 8) return 10;
    vDSP_vdiv(b, 1, result, 2, result, 2, 3);
    if (result[0] != 2 || result[2] != -2 || result[4] != -0.75f) return 11;
    vDSP_Length index = 0;
    float peak = 0, energy = 0;
    vDSP_maxmgvi(a, 2, &peak, &index, 3);
    vDSP_svesq(a, 2, &energy, 3);
    if (peak != 6 || index != 4 || energy != 46) return 12;
    double wide[3], dot = 0;
    vDSP_vspdp(a, 2, wide, 1, 3);
    vDSP_dotprD(wide, 1, wide + 2, -1, &dot, 3);
    if (dot != 21) return 20;
    vDSP_vdpsp(wide, 1, result, 2, 3);
    if (result[0] != 1 || result[2] != -3 || result[4] != 6 || result[1] != 7 || result[3] != 8) return 21;

    const double matrix[] = {1, 2, 3, 4, 5, 6};
    double transpose[6], gram[4];
    vDSP_mtransD(matrix, 1, transpose, 1, 3, 2);
    vDSP_mmulD(matrix, 1, transpose, 1, gram, 1, 2, 2, 3);
    if (transpose[1] != 4 || transpose[2] != 2 || gram[0] != 14 || gram[1] != 32 ||
        gram[2] != 32 || gram[3] != 77) return 13;

    const DSPComplex impulse[] = {{0, 0}, {1, 0}, {0, 0}, {0, 0}};
    float re[4], im[4], power[4];
    DSPSplitComplex z = {re, im};
    vDSP_ctoz(impulse, 2, &z, 1, 4);
    FFTSetup setup = vDSP_create_fftsetup(2, kFFTRadix2);
    if (!setup) return 14;
    vDSP_fft_zip(setup, &z, 1, 2, FFT_FORWARD);
    vDSP_zvmags(&z, 1, power, 1, 4);
    if (re[0] != 1 || im[1] != -1 || re[2] != -1 || im[3] != 1) return 15;
    vDSP_fft_zip(setup, &z, 1, 2, FFT_INVERSE);
    vDSP_destroy_fftsetup(setup);
    for (int i = 0; i < 4; ++i)
        if (power[i] != 1 || fabsf(re[i] - 4 * impulse[i].real) > 1e-5f || fabsf(im[i]) > 1e-5f) return 16;

    const int n = 3;
    const double base[] = {2, 3, 4}, exponent[] = {3, 2, 0.5};
    double powers[3];
    vvpow(powers, exponent, base, &n);
    if (powers[0] != 8 || powers[1] != 9 || powers[2] != 2) return 17;
    float roots[] = {1, 4, 9, 88};
    vvsqrtf(roots, roots, &n);
    if (roots[0] != 1 || roots[1] != 2 || roots[2] != 3 || roots[3] != 88) return 18;
    return 0;
}

int main(void) {
    int status = blas();
    if (!status) status = vectors();
    if (status) return status;
    puts("SDK Accelerate passed");
    return 0;
}
