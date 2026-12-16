#ifndef DC_GFX_EXT_H
#define DC_GFX_EXT_H
/* Dreamcast-only display-list markers read by the renderer (src/dreamcast/main.c), emitted as
   "BLND" sentinel words that are never real GBI commands. Nothing on the N64 build. */
#ifdef LINUX
/* The PVR has one fog colour register per frame, so an object's own fog colour (Link's red
   i-frame flash, an enemy's hit flash) is baked into its vertex colours between DFL1 (on: the
   next fog colour is the object's) and DFL0 (off). Unpaired offs are harmless. */
#define gDPDcOwnFog(pkt, on)                                  \
    {                                                         \
        Gfx* _g = (Gfx*)(pkt);                                \
        _g->words.w0 = 0x424C4E44;                            \
        _g->words.w1 = (on) ? 0x44464C31 : 0x44464C30;        \
    }                                                         \
    (void)0
#else
#define gDPDcOwnFog(pkt, on) (void)0
#endif
#endif
