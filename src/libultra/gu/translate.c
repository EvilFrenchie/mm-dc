#include "ultra64.h"

void guTranslateF(f32 m[4][4], f32 x, f32 y, f32 z) {
#ifdef __DREAMCAST__
    if ((((uintptr_t)m) & 7) == 0) { /* sh4zam's stores need 8-byte alignment */
        shz_mat4x4_init_translation((shz_mat4x4_t*)m, x, y, z);
        return;
    }
#endif
    /* unaligned (or non-DC): plain C */
    guMtxIdentF(m);

    m[3][0] = x;
    m[3][1] = y;
    m[3][2] = z;
}

void guTranslate(Mtx* m, f32 x, f32 y, f32 z) {
#ifdef __DREAMCAST__
    guTranslateF((void*)m, x, y, z);
#else
    f32 mf[4][4];

    guTranslateF(mf, x, y, z);

    guMtxF2L(mf, m);
#endif
}
