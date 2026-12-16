#ifndef DC_LIBC_COMPAT_H
#define DC_LIBC_COMPAT_H
/*
 * Force-included into every Dreamcast compile (Makefile.dc: -include).
 *
 * The N64 build uses the decomp's own include/libc headers; the Dreamcast build uses
 * newlib instead, which lacks a few constants MM's include/libc/math.h adds. Values are
 * copied from there so results match the N64. Note SHRT_MAX is a FLOAT in MM (it is only
 * used to scale collision normals); an integer SHRT_MAX from <limits.h> would turn
 * some of those expressions into integer division.
 */
#include <math.h>
#include <float.h>
#include <limits.h>

#ifndef M_PIf
#define M_PIf 3.14159265358979323846f
#endif
#ifndef M_SQRT2f
#define M_SQRT2f 1.41421356237309504880f
#endif
#ifndef M_SQRT1_2f
#define M_SQRT1_2f 0.70710678118654752440f
#endif

#undef SHRT_MAX
#define SHRT_MAX 32767.0f

#endif
