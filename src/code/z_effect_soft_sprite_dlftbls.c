#include "z64effect_ss.h"
#include "segment_symbols.h"

// Profile and linker symbol declarations (used in the table below)
#define DEFINE_EFFECT_SS(name, _enumValue) \
    extern EffectSsProfile name##_Profile; \
    DECLARE_OVERLAY_SEGMENT(name)

#define DEFINE_EFFECT_SS_UNSET(_enumValue)

#include "tables/effect_ss_table.h"

#undef DEFINE_EFFECT_SS
#undef DEFINE_EFFECT_SS_UNSET

#define DEFINE_EFFECT_SS(name, _enumValue)                                                                  \
    {                                                                                                       \
        ROM_FILE(ovl_##name), SEGMENT_START(ovl_##name), SEGMENT_END(ovl_##name), NULL, &name##_Profile, 1, \
    },

#define DEFINE_EFFECT_SS_UNSET(_enumValue) { 0 },

#ifdef LINUX /* DC: every overlay is linked into the program, so every entry is internal (as in oot-dc). */
#undef DEFINE_EFFECT_SS
#define DEFINE_EFFECT_SS(name, _enumValue) { ROM_FILE_UNSET, NULL, NULL, NULL, &name##_Profile, 1 },
#endif

EffectSsOverlay gEffectSsOverlayTable[EFFECT_SS_TYPE_MAX] = {
#include "tables/effect_ss_table.h"
};

#undef DEFINE_EFFECT_SS
#undef DEFINE_EFFECT_SS_UNSET

#ifdef LINUX
/* DC: static-variable reset of each effect overlay (pc_tools/dc_ovl_statics.py), run where
   the N64 loads the overlay (see EffectSs_Spawn) */
#define DEFINE_EFFECT_SS(name, _enumValue) void DcOvlReset_ovl_##name(void);
#define DEFINE_EFFECT_SS_UNSET(_enumValue)
#include "tables/effect_ss_table.h"
#undef DEFINE_EFFECT_SS
#undef DEFINE_EFFECT_SS_UNSET
#define DEFINE_EFFECT_SS(name, _enumValue) DcOvlReset_ovl_##name,
#define DEFINE_EFFECT_SS_UNSET(_enumValue) NULL,
void (*const gDcEffectSsOverlayReset[EFFECT_SS_TYPE_MAX])(void) = {
#include "tables/effect_ss_table.h"
};
#undef DEFINE_EFFECT_SS
#undef DEFINE_EFFECT_SS_UNSET
#endif
