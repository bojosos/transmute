#ifndef ALCHEMY_ACCELERATE_VFORCE_H
#define ALCHEMY_ACCELERATE_VFORCE_H
#ifdef __cplusplus
extern "C" {
#endif

#define ALCHEMY_VV_UNARY(name) \
    void vv##name(double *out, const double *x, const int *n); \
    void vv##name##f(float *out, const float *x, const int *n);
ALCHEMY_VV_UNARY(sqrt)
ALCHEMY_VV_UNARY(rsqrt)
ALCHEMY_VV_UNARY(rec)
ALCHEMY_VV_UNARY(exp)
ALCHEMY_VV_UNARY(exp2)
ALCHEMY_VV_UNARY(expm1)
ALCHEMY_VV_UNARY(log)
ALCHEMY_VV_UNARY(log2)
ALCHEMY_VV_UNARY(log10)
ALCHEMY_VV_UNARY(log1p)
ALCHEMY_VV_UNARY(fabs)
ALCHEMY_VV_UNARY(floor)
ALCHEMY_VV_UNARY(ceil)
ALCHEMY_VV_UNARY(sin)
ALCHEMY_VV_UNARY(cos)
ALCHEMY_VV_UNARY(tan)
ALCHEMY_VV_UNARY(asin)
ALCHEMY_VV_UNARY(acos)
ALCHEMY_VV_UNARY(atan)
ALCHEMY_VV_UNARY(sinh)
ALCHEMY_VV_UNARY(cosh)
ALCHEMY_VV_UNARY(tanh)
ALCHEMY_VV_UNARY(asinh)
ALCHEMY_VV_UNARY(acosh)
ALCHEMY_VV_UNARY(atanh)
#undef ALCHEMY_VV_UNARY

/* The exponent precedes the base in vvpow and vvpows. */
#define ALCHEMY_VV_BINARY(name) \
    void vv##name(double *out, const double *y, const double *x, const int *n); \
    void vv##name##f(float *out, const float *y, const float *x, const int *n);
ALCHEMY_VV_BINARY(pow)
ALCHEMY_VV_BINARY(pows)
ALCHEMY_VV_BINARY(atan2)
ALCHEMY_VV_BINARY(div)
ALCHEMY_VV_BINARY(fmod)
ALCHEMY_VV_BINARY(remainder)
ALCHEMY_VV_BINARY(copysign)
ALCHEMY_VV_BINARY(nextafter)
#undef ALCHEMY_VV_BINARY
void vvsincos(double *sine, double *cosine, const double *x, const int *n);
void vvsincosf(float *sine, float *cosine, const float *x, const int *n);

#ifdef __cplusplus
}
#endif
#endif
