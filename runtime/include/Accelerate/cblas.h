#ifndef ALCHEMY_ACCELERATE_CBLAS_H
#define ALCHEMY_ACCELERATE_CBLAS_H
/* Alchemy's LP64 CBLAS interface uses 32-bit dimensions and increments. */
#ifdef __cplusplus
extern "C" {
#endif

typedef enum CBLAS_ORDER { CblasRowMajor = 101, CblasColMajor = 102 } CBLAS_ORDER;
typedef enum CBLAS_TRANSPOSE { CblasNoTrans = 111, CblasTrans = 112, CblasConjTrans = 113 } CBLAS_TRANSPOSE;
typedef enum CBLAS_UPLO { CblasUpper = 121, CblasLower = 122 } CBLAS_UPLO;
typedef enum CBLAS_DIAG { CblasNonUnit = 131, CblasUnit = 132 } CBLAS_DIAG;
typedef enum CBLAS_SIDE { CblasLeft = 141, CblasRight = 142 } CBLAS_SIDE;

#define ALCHEMY_REAL_BLAS(P, T) \
    T cblas_##P##dot(int n, const T *x, int incX, const T *y, int incY); \
    T cblas_##P##nrm2(int n, const T *x, int incX); \
    T cblas_##P##asum(int n, const T *x, int incX); \
    void cblas_##P##copy(int n, const T *x, int incX, T *y, int incY); \
    void cblas_##P##swap(int n, T *x, int incX, T *y, int incY); \
    void cblas_##P##scal(int n, T alpha, T *x, int incX); \
    void cblas_##P##axpy(int n, T alpha, const T *x, int incX, T *y, int incY); \
    void cblas_##P##gemv(CBLAS_ORDER order, CBLAS_TRANSPOSE trans, int m, int n, T alpha, \
                         const T *a, int lda, const T *x, int incX, T beta, T *y, int incY); \
    void cblas_##P##ger(CBLAS_ORDER order, int m, int n, T alpha, const T *x, int incX, \
                        const T *y, int incY, T *a, int lda); \
    void cblas_##P##gemm(CBLAS_ORDER order, CBLAS_TRANSPOSE transA, CBLAS_TRANSPOSE transB, \
                         int m, int n, int k, T alpha, const T *a, int lda, const T *b, int ldb, \
                         T beta, T *c, int ldc); \
    void cblas_##P##syrk(CBLAS_ORDER order, CBLAS_UPLO uplo, CBLAS_TRANSPOSE trans, int n, int k, \
                         T alpha, const T *a, int lda, T beta, T *c, int ldc); \
    void cblas_##P##trsm(CBLAS_ORDER order, CBLAS_SIDE side, CBLAS_UPLO uplo, CBLAS_TRANSPOSE trans, \
                         CBLAS_DIAG diag, int m, int n, T alpha, const T *a, int lda, T *b, int ldb);
ALCHEMY_REAL_BLAS(s, float)
ALCHEMY_REAL_BLAS(d, double)
#undef ALCHEMY_REAL_BLAS

/* Complex CBLAS takes interleaved components, including scalar factors passed by address. */
#define ALCHEMY_COMPLEX_BLAS(P) \
    void cblas_##P##dotc_sub(int n, const void *x, int incX, const void *y, int incY, void *result); \
    void cblas_##P##dotu_sub(int n, const void *x, int incX, const void *y, int incY, void *result); \
    void cblas_##P##axpy(int n, const void *alpha, const void *x, int incX, void *y, int incY); \
    void cblas_##P##gemv(CBLAS_ORDER order, CBLAS_TRANSPOSE trans, int m, int n, const void *alpha, \
                         const void *a, int lda, const void *x, int incX, const void *beta, void *y, int incY); \
    void cblas_##P##gemm(CBLAS_ORDER order, CBLAS_TRANSPOSE transA, CBLAS_TRANSPOSE transB, \
                         int m, int n, int k, const void *alpha, const void *a, int lda, const void *b, int ldb, \
                         const void *beta, void *c, int ldc);
ALCHEMY_COMPLEX_BLAS(c)
ALCHEMY_COMPLEX_BLAS(z)
#undef ALCHEMY_COMPLEX_BLAS

#ifdef __cplusplus
}
#endif
#endif
