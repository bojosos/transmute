#ifndef ALCHEMY_SIMD_H
#define ALCHEMY_SIMD_H

/* Clang vectors retain the Apple target's lane access, alignment and calling
 * convention, including the padding of three-element vectors. */
#define ALCHEMY_SIMD_TYPE(scalar, name, lanes) \
    typedef scalar simd_##name##lanes __attribute__((ext_vector_type(lanes))); \
    typedef simd_##name##lanes vector_##name##lanes
#define ALCHEMY_SIMD_FAMILY(scalar, name) \
    ALCHEMY_SIMD_TYPE(scalar, name, 2); \
    ALCHEMY_SIMD_TYPE(scalar, name, 3); \
    ALCHEMY_SIMD_TYPE(scalar, name, 4)
ALCHEMY_SIMD_FAMILY(signed char, char);
ALCHEMY_SIMD_FAMILY(unsigned char, uchar);
ALCHEMY_SIMD_FAMILY(short, short);
ALCHEMY_SIMD_FAMILY(unsigned short, ushort);
ALCHEMY_SIMD_FAMILY(int, int);
ALCHEMY_SIMD_FAMILY(unsigned int, uint);
ALCHEMY_SIMD_FAMILY(long, long);
ALCHEMY_SIMD_FAMILY(unsigned long, ulong);
ALCHEMY_SIMD_FAMILY(float, float);
ALCHEMY_SIMD_FAMILY(double, double);
#undef ALCHEMY_SIMD_FAMILY
#undef ALCHEMY_SIMD_TYPE

/* Comparisons yield integer masks. A lane is true when its top bit is set.
 * The sizeof operand does not evaluate the vector expression a second time. */
#define simd_all(mask) (((__builtin_reduce_and(mask) >> (sizeof((mask)[0]) * 8 - 1)) & 1) != 0)
#define simd_any(mask) (((__builtin_reduce_or(mask) >> (sizeof((mask)[0]) * 8 - 1)) & 1) != 0)
#define vector_all(mask) simd_all(mask)
#define vector_any(mask) simd_any(mask)
#endif
