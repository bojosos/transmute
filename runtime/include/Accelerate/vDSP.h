#ifndef ALCHEMY_ACCELERATE_VDSP_H
#define ALCHEMY_ACCELERATE_VDSP_H
#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned long vDSP_Length;
typedef long vDSP_Stride;
typedef struct { float real, imag; } DSPComplex;
typedef struct { double real, imag; } DSPDoubleComplex;
typedef struct { float *realp, *imagp; } DSPSplitComplex;
typedef struct { double *realp, *imagp; } DSPDoubleSplitComplex;
typedef struct OpaqueFFTSetup *FFTSetup;
typedef struct OpaqueFFTSetupD *FFTSetupD;
typedef int FFTDirection;
typedef int FFTRadix;
enum { kFFTDirection_Forward = 1, kFFTDirection_Inverse = -1, kFFTRadix2 = 0 };
#define FFT_FORWARD kFFTDirection_Forward
#define FFT_INVERSE kFFTDirection_Inverse
#define FFT_RADIX2 kFFTRadix2
enum { vDSP_HANN_DENORM = 0, vDSP_HALF_WINDOW = 1, vDSP_HANN_NORM = 2 };

/* Paired single and double precision entry points. Strides count elements. */
#define ALCHEMY_DSP_BINARY(op) \
    void vDSP_##op(const float *, vDSP_Stride, const float *, vDSP_Stride, float *, vDSP_Stride, vDSP_Length); \
    void vDSP_##op##D(const double *, vDSP_Stride, const double *, vDSP_Stride, double *, vDSP_Stride, vDSP_Length);
ALCHEMY_DSP_BINARY(vadd)
ALCHEMY_DSP_BINARY(vmul)
/* vsub and vdiv take the subtrahend or divisor first. */
ALCHEMY_DSP_BINARY(vsub)
ALCHEMY_DSP_BINARY(vdiv)
ALCHEMY_DSP_BINARY(vmin)
ALCHEMY_DSP_BINARY(vmax)
ALCHEMY_DSP_BINARY(vminmg)
ALCHEMY_DSP_BINARY(vmaxmg)
#undef ALCHEMY_DSP_BINARY

#define ALCHEMY_DSP_REDUCE(op) \
    void vDSP_##op(const float *, vDSP_Stride, float *, vDSP_Length); \
    void vDSP_##op##D(const double *, vDSP_Stride, double *, vDSP_Length);
ALCHEMY_DSP_REDUCE(sve)
ALCHEMY_DSP_REDUCE(svemg)
ALCHEMY_DSP_REDUCE(svesq)
ALCHEMY_DSP_REDUCE(meanv)
ALCHEMY_DSP_REDUCE(meanmgv)
ALCHEMY_DSP_REDUCE(measqv)
ALCHEMY_DSP_REDUCE(rmsqv)
ALCHEMY_DSP_REDUCE(maxv)
ALCHEMY_DSP_REDUCE(minv)
ALCHEMY_DSP_REDUCE(maxmgv)
ALCHEMY_DSP_REDUCE(minmgv)
#undef ALCHEMY_DSP_REDUCE

#define ALCHEMY_DSP_REAL(S, T) \
    void vDSP_vclr##S(T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vfill##S(const T *, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vramp##S(const T *start, const T *step, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vabs##S(const T *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vneg##S(const T *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vsq##S(const T *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vsadd##S(const T *, vDSP_Stride, const T *, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vsmul##S(const T *, vDSP_Stride, const T *, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vsdiv##S(const T *, vDSP_Stride, const T *, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vclip##S(const T *, vDSP_Stride, const T *low, const T *high, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vsma##S(const T *, vDSP_Stride, const T *, const T *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_vma##S(const T *, vDSP_Stride, const T *, vDSP_Stride, const T *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_dotpr##S(const T *, vDSP_Stride, const T *, vDSP_Stride, T *, vDSP_Length); \
    void vDSP_maxvi##S(const T *, vDSP_Stride, T *, vDSP_Length *index, vDSP_Length); \
    void vDSP_minvi##S(const T *, vDSP_Stride, T *, vDSP_Length *index, vDSP_Length); \
    void vDSP_maxmgvi##S(const T *, vDSP_Stride, T *, vDSP_Length *index, vDSP_Length); \
    void vDSP_hann_window##S(T *, vDSP_Length, int); \
    void vDSP_hamm_window##S(T *, vDSP_Length, int); \
    void vDSP_blkman_window##S(T *, vDSP_Length, int); \
    void vDSP_conv##S(const T *, vDSP_Stride, const T *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length, vDSP_Length); \
    void vDSP_mtrans##S(const T *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length cols, vDSP_Length rows); \
    void vDSP_mmul##S(const T *, vDSP_Stride, const T *, vDSP_Stride, T *, vDSP_Stride, \
                      vDSP_Length rows, vDSP_Length cols, vDSP_Length inner);
ALCHEMY_DSP_REAL(, float)
ALCHEMY_DSP_REAL(D, double)
#undef ALCHEMY_DSP_REAL
void vDSP_vspdp(const float *, vDSP_Stride, double *, vDSP_Stride, vDSP_Length);
void vDSP_vdpsp(const double *, vDSP_Stride, float *, vDSP_Stride, vDSP_Length);

#define ALCHEMY_DSP_COMPLEX(S, T, C, Z) \
    void vDSP_ctoz##S(const C *, vDSP_Stride, const Z *, vDSP_Stride, vDSP_Length); \
    void vDSP_ztoc##S(const Z *, vDSP_Stride, C *, vDSP_Stride, vDSP_Length); \
    void vDSP_zvmul##S(const Z *, vDSP_Stride, const Z *, vDSP_Stride, const Z *, vDSP_Stride, vDSP_Length, int); \
    void vDSP_zvmags##S(const Z *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length); \
    void vDSP_zvabs##S(const Z *, vDSP_Stride, T *, vDSP_Stride, vDSP_Length); \
    FFTSetup##S vDSP_create_fftsetup##S(vDSP_Length log2n, FFTRadix radix); \
    void vDSP_destroy_fftsetup##S(FFTSetup##S); \
    void vDSP_fft_zip##S(FFTSetup##S, const Z *, vDSP_Stride, vDSP_Length log2n, FFTDirection); \
    void vDSP_fft_zrip##S(FFTSetup##S, const Z *, vDSP_Stride, vDSP_Length log2n, FFTDirection); \
    void vDSP_fft_zop##S(FFTSetup##S, const Z *, vDSP_Stride, const Z *, vDSP_Stride, vDSP_Length log2n, FFTDirection);
ALCHEMY_DSP_COMPLEX(, float, DSPComplex, DSPSplitComplex)
ALCHEMY_DSP_COMPLEX(D, double, DSPDoubleComplex, DSPDoubleSplitComplex)
#undef ALCHEMY_DSP_COMPLEX

#ifdef __cplusplus
}
#endif
#endif
