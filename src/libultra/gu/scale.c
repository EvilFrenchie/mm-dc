#include "ultra64.h"

void guScaleF(f32 m[4][4], f32 x, f32 y, f32 z) {
#ifdef __DREAMCAST__
    if ((((uintptr_t)m) & 7) == 0) { /* sh4zam's stores need 8-byte alignment */
        shz_mat4x4_init_scale((shz_mat4x4_t*)m, x, y, z);
        return;
    }
#endif
    /* unaligned (or non-DC): plain C */
    guMtxIdentF(m);

    m[0][0] = x;
    m[1][1] = y;
    m[2][2] = z;
    m[3][3] = 1;
}

void guScale(Mtx* m, f32 x, f32 y, f32 z) {
#ifdef __DREAMCAST__
    guScaleF((void*)m, x, y, z);
#else
    f32 mf[4][4];

    guScaleF(mf, x, y, z);

    guMtxF2L(mf, m);
#endif
}
