#include "ultra64.h"
#include "PR/gs2dex.h"
#include "gfx.h"
#include "macros.h"
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <kos.h>
#include <malloc.h>
#include "main.h"
/* The per-triangle path (push_triangle -> emit_triangle_n64 -> emit_triangle_fast, ~6.4 KB)
   in one section, so the three are contiguous and never evict each other from the SH4's
   8 KB direct-mapped instruction cache. Linked as they fell, push_triangle and
   emit_triangle_fast overlapped by ~1 KB of cache index and both run for every triangle.
   Flycast does not model the cache; on hardware the renderer took 48 ms a frame in South
   Clock Town against Flycast's 28. -DDC_NO_TRI_SECTION links them as before. */
#define DC_HWC_N 6 /* hardware counter events, see hwc_begin */
#ifndef DC_NO_TRI_SECTION
#define DC_TRI_SECTION __attribute__((section(".text.dctri")))
#else
#define DC_TRI_SECTION
#endif
//KOS_INIT_FLAGS(INIT_IRQ | INIT_CDROM | INIT_THD_PREEMPT | INIT_CDROM | INIT_CONTROLLER | INIT_VMU | INIT_PURUPURU);
/* Set to 0 to disable audio (music and sound effects play through the AICA; samples are
   streamed from the disc into sound RAM, see src/audio/lib/aica_synth.c). */
#ifndef DC_ENABLE_AUDIO
#define DC_ENABLE_AUDIO 1
#endif
int gDcEnableAudio = DC_ENABLE_AUDIO;

/* The renderer state its per-vertex and per-triangle code reads, gathered into one block of
   cache lines (section .data.dchot) instead of ~35 lines spread over 4 MB: the display lists,
   vertices and textures streaming through the 16 KB direct-mapped data cache kept evicting
   them (emit_triangle_fast took 29% of Clock Town's data-cache misses). -DDC_NO_HOT: as before. */
#ifndef DC_NO_HOT
#define DC_HOT __attribute__((section(".data.dchot")))
#else
#define DC_HOT
#endif
#ifdef DC_ZERO_TRACE
u32 gDcZeroTris, gDcZeroDl;
#endif
int fog_dirty = 0;
float gl_fog_start;
float gl_fog_end;
DC_HOT float max_z = 0.0f;
void Main(void* arg);
void __osTimerServicesInit(void);
static int sDmgFlash = 0;
extern uintptr_t gSegments[16];
void flush_triangles(void);
void* pc_resolve_addr(u32 addr);

/* The shared decorative flame-mask texture (gameplay_keep). It is the ONLY tile-0
   that should drive the multi-tex stencil path; everything else uses simple lerp.
   MM: the same 32x128 I4 mask is gEffFireMaskTex. */
extern u64 gEffFireMaskTex[];
#define gDecorativeFlameMaskTex gEffFireMaskTex

/* Morpha's tentacle/water caustic texture (object_mo). Used as a tight tile-0
   discriminator for the tentacle recolor so it can't collide with other
   sDoAdd==2 blue-env surfaces (e.g. Link's spin-charge effect).
   MM: Morpha is OoT-only. A private dummy, so the special case never matches; DC_MORPHA
   (0 here) compiles the checks out: they cost two address lookups per triangle on every
   sDoAdd==2 surface (3.6% of the triangle code's samples in Clock Town). */
static u64 gMorphaWaterTex[1];
#ifndef DC_MORPHA
#define DC_MORPHA 0
#endif

/* Freezard / ice-chest steam puff (object_fz, single I4 texture). Tile-0
   discriminator to force ADDITIVE blend for the steam — its transparent texels
   are black (intensity 0), so normal alpha-blend + bilinear bleeds a dark fringe. */
extern u64 gFreezardSteamTex[];

//#define RENDER_240P

/* Render resolution (compile-time). Default: 640x480, with N64 320x240 coords
   scaled x2. Build with -DRENDER_240P for native 320x240 (x1 scale, no upscale,
   ~quarter the fill). SCREEN_SCALE is the float coord multiplier; SCREEN_SCALE_I
   the integer (scissor) one; DC_FB_W/H the framebuffer dimensions. */
#ifdef RENDER_240P
#define SCREEN_SCALE   1.0f
#define SCREEN_SCALE_I 1
#define DC_FB_W 320
#define DC_FB_H 240
#else
#define SCREEN_SCALE   2.0f
#define SCREEN_SCALE_I 2
#define DC_FB_W 640
#define DC_FB_H 480
#endif

static u8 pvrOOM = 0;
#ifdef DC_WIPE_TRACE
static int sWipeTrace; /* frames after a wipe to trace */
#endif
static u32 sOomLogged; /* PVROOM: diagnostics cap */

static int sFrameCount = 0;
static u32 sRdpHalf1 = 0;
static int sMatrixDirty = 1;
static u64 sCombineMode = 0;
static kthread_t* sMainThread;
/* static */ volatile int sVblCounter;
static volatile int sLastVbl;
static uint32_t sFpsTimer = 0;
static uint32_t sFpsCounter = 0;
static float sFps = 0.0f;
static int sAlphaTestEnabled = 0;
static u32 sTlutChecksum = 0;
static int sTlutDirty = 1;
static DC_HOT int sDepthTestEnabled = 1;
static int sDepthWriteEnabled = 1;
static float sFillColor[4] = { 0, 0, 0, 1 };
static float sFogColor[4] = { 0, 0, 0, 1 };
static float sFogColor2[4] = { 0, 0, 0, 1 };
static float sBlendColor[4] = { 0, 0, 0, 1 };
static DC_HOT int16_t sFogMul;
static int16_t sFogOfs;
static u8 sFogChanged;
static u8 sFogColChanged;
/* DC fog-color-redirect (custom DL op "BLND"/"DFLS"): the PVR fog-color register
   is global / once-per-frame, so an object that wants its OWN fog color (e.g.
   Link's i-frame damage flash, Gfx_SetFog2 red) loses to the scene's. While the
   flag is set, the per-vertex fog factor is baked into the vertex color toward
   the captured color instead of routed through the global register. */
static DC_HOT u8 sDamageFlash = 0;
static u8 sDamageCapture = 0;
static u8 sDamageR = 255, sDamageG = 0, sDamageB = 0;
/* DIAG: per-frame min/max fog factor across lit vertices (near vs far) */

static u8 sDrawingSkybox = 0;

#define NEAR_PLANE 0.01f
/* MM's microcode (F3DZEX2 NoN) does not clip at the near plane: geometry between the camera
   and the near plane is drawn, and only the guard band (whose planes meet at w = 0) bounds it.
   Clipping at z = -w dropped a hedge wall right beside the camera at Deku Palace. The PVR's
   depth is 1/w, so these vertices need no z range. -DDC_NEARCLIP_ON=1 restores the clip. */
#ifndef DC_NEARCLIP_ON
#define DC_NEARCLIP_ON 0
#endif
#ifndef CLIP_GUARD
#define CLIP_GUARD 2.0f
#endif
/* CLIP_GUARD: guard band, in viewport half-extents: MM's gsSPClipRatio(FRUSTRATIO_2) */

static DC_HOT float sViewportScaleX = 160.0f;
static DC_HOT float sViewportScaleY = 120.0f;
static DC_HOT float sViewportTransX = 160.0f;
static DC_HOT float sViewportTransY = 120.0f;

static float sPolygonOffsetBias = 0.0f;

/* ============ PROFILING ============ */
/* Per-section CPU timing. File-scope start vars so BEGIN/END need not share a
   scope; safe as long as a section isn't re-entered recursively (none are).
   Note: sPF_Tex includes sPF_TexUpload, and sPF_Combiner overlaps sPF_Tri. */
static uint64_t sPF_Tex = 0, sPF_TexUpload = 0, sPF_Vtx = 0, sPF_Tri = 0;
static uint64_t sPF_Mtx = 0, sPF_Combiner = 0, sPF_Draw2D = 0;
static uint64_t _pb_sPF_Tex, _pb_sPF_TexUpload, _pb_sPF_Vtx, _pb_sPF_Tri;
static uint64_t _pb_sPF_Mtx, _pb_sPF_Combiner, _pb_sPF_Draw2D;
/* PROF_ENABLE 0 = no per-section timing (no timer_ns_gettime64 calls) → shows the
   TRUE frame cost a ship build pays. Set to 1 to get the cpu ms/frame breakdown. */
#ifdef DC_BOOT_TRACE
#define PROF_ENABLE 1
#else
#define PROF_ENABLE 0
#endif
#if PROF_ENABLE
#define PROF_BEGIN(acc) (_pb_##acc = timer_ns_gettime64())
#define PROF_END(acc)   (acc += timer_ns_gettime64() - _pb_##acc)
#else
#define PROF_BEGIN(acc) ((void)0)
#define PROF_END(acc)   ((void)0)
#endif
#define NS_TO_MS(ns) ((ns) / 1000000.0)
#define PROF_REPORT_INTERVAL_MS 10000

static uint64_t sPA_Total = 0;
static u32 sDbgTexMiss = 0, sDbgTexMissTexels = 0;
#ifdef DC_HITCH_LOG
u32 gDcHitchMissAddr[8], gDcHitchMissN;
#endif
/* Coarse per-frame split (once-per-frame timers, negligible overhead, on even
   when PROF_ENABLE=0): CPU display-list walk vs CPU flush vs GPU wait. */
static uint64_t sFrameWalkNs = 0, sFrameFlushNs = 0, sFrameFinishNs = 0;
/* Localizing the un-instrumented walk_dl time: per-command state-handler buckets
   (cheap — these fire per state change, not per triangle). */
static uint64_t sWalkCombineNs = 0, sWalkOmodeNs = 0, sWalkTexNs = 0;
/* G_LOADTLUT redundancy: how often the palette CONTENT is unchanged (hash-based,
   safe against in-place palette modification — pointer dedup is NOT safe in OoT). */
static u32 sTlutCalls = 0, sTlutRedundant = 0;
static u16 __attribute__((aligned(8))) sLastTlutRaw[256];
static int sLastTlutOffset = -1, sLastTlutCount = -1, sLastTlutType = -1;
#ifdef DC_EMIT_STATS
extern u32 gDcEs[32], gDcEsHdr, gDcEsRebuild, gDcEsEvc; /* defined near tri_draw_invisible */
extern u32 gDcEsPairs, gDcEsPairsFast, gDcEsPairsQuad;
#endif
/* WALK_STATS 0 = scaffolding dormant: TIMED runs the call WITHOUT the 2 timer
   reads, and the detailed per-frame perf report is skipped (the FPS line stays).
   Set to 1 to re-enable the full walk-internals/loadtlut/emit/cpu breakdown. */
#ifdef DC_BOOT_TRACE
#define WALK_STATS 1
#else
#define WALK_STATS 0
#endif

/* One-shot diagnostic: dump shade/combiner/alpha for the Morpha-class deep-blue
   multitex draws (env ~= 0,100,255). Throttled. Set to 0 to silence. */
#define MORPHA_PROBE 1


/* DIAGNOSTIC: amplify the Morpha tentacle's env-map texgen UV variation to tighten
   its smeared caustic highlights. 1.0 = current (smeared). Tune up = tighter. */
#define MORPHA_TEXGEN_MUL 2.0f

/* DIAGNOSTIC: deepen the Morpha tentacle body via TRANSPARENCY only — lowering the
   surface alpha lets the dark room show through and darken the blue mass, without
   touching the offset (which also feeds the highlights and yellows them if scaled).
   1.0 = opaque/light, lower = more see-through/deeper. */
#define MORPHA_BODY_ALPHA  0.70f

/* Morpha tentacle recolor (the "fake it" path). PVR computes per pixel:
       rgb = TEXEL0(caustic) * packed_rgb + oargb
   Setting oargb = the body color D and packed_rgb = (white - D) makes
   caustic=0 -> D (dark-blue body) and caustic=1 -> white (bright highlight).
   D is the dark translucent body color; tune freely. */
#define MORPHA_BODY_R  0
#define MORPHA_BODY_G  0
#define MORPHA_BODY_B  (32/2)

#if WALK_STATS
#define TIMED(acc, call) do { uint64_t _tt = timer_ns_gettime64(); call; acc += timer_ns_gettime64() - _tt; } while (0)
#else
#define TIMED(acc, call) do { (void)(acc); call; } while (0)
#endif
static uint64_t sPA_FrameMin = UINT64_MAX;
static uint64_t sPA_FrameMax = 0;
static uint32_t sPC_Frames = 0;
static uint32_t sDbgFrameNo = 0; /* never reset; trace use */
static u32 sDbgLastVtx, sDbgLastDl; /* trace: segment address of the last G_VTX and its DL */
static uint64_t sProf_ReportTimer = 0;

static u32 sLastTexAddr = 0;
static u32 sLastTexFmt = 0;
static u32 sLastTexSiz = 0;
static u32 sLastTexWidth = 0;
static u32 sLastTexHeight = 0;
static u32 sLastTexLine = 0;
static u32 sLastTexPalette = 0;
static TexHandle sLastTexResult = 0;

#ifdef DC_HITCH_QUIET /* timers on, prints off (on-console profiling, dc_prof.c) */
#define HITCH_PRINTF(...) ((void)0)
#else
#define HITCH_PRINTF printf
#endif
#if defined(DC_PROFILE) || defined(DC_DEBUG_INFO)
#include "dc_prof.h"
#endif
#include "dc_diag.h"
#include <assert.h>

#ifdef DC_HITCH_LOG
uint64_t gDcTexConvNs, gDcTexLoadNs; /* texture-miss time: decode/convert/pad, twiddle+VRAM */
#endif
static volatile int sVblWaitTarget; /* counter value WaitForVBlank waits for; 0 when not waiting */
#ifdef DC_PROFILE
extern volatile int gDcProfInVblankWait;
#endif
#ifdef DC_HITCH_LOG
volatile u32 gDcVblMaxGapUs; /* longest time between two vblank IRQs since last read */
volatile uint64_t gDcVblTimeUs[8]; /* time of vblank n, at [n & 7] */
u32 gDcWakeLateUs, gDcWakeEntryVbl, gDcWakeLoops;
#endif
#ifdef DC_FLIP_LOG
/* -DDC_FLIP_LOG: vblanks between the screen flips KOS actually did (its page-flip count),
   as a histogram printed every 200 flips: how evenly frames reach the screen. */
static volatile u32 sFlipHist[8], sFlipN;
static void flip_log_vbl(void) {
    static size_t sLastFc;
    static int sLastFlipVbl;
    pvr_stats_t st;

    if (pvr_get_stats(&st) == 0 && st.frame_count != sLastFc) {
        int d = sVblCounter - sLastFlipVbl;
        sFlipHist[d < 0 ? 0 : (d > 7 ? 7 : d)]++;
        sFlipN++;
        sLastFlipVbl = sVblCounter;
        sLastFc = st.frame_count;
    }
}
static void flip_log_report(void) {
    if (sFlipN >= 200) {
        printf("FLIPS (vblanks 1..7+): %u %u %u %u %u %u %u\n", (unsigned)sFlipHist[1], (unsigned)sFlipHist[2],
               (unsigned)sFlipHist[3], (unsigned)sFlipHist[4], (unsigned)sFlipHist[5], (unsigned)sFlipHist[6],
               (unsigned)sFlipHist[7]);
        for (int i = 0; i < 8; i++) sFlipHist[i] = 0;
        sFlipN = 0;
    }
}
#endif
#ifdef DC_DEBUG_INFO
volatile u32 gDcPvrErr[5]; /* ISP out of memory, OPB out of memory, TA input error, TA overflow, strip halt */
static void pvr_err_irq(uint32_t code, void* data) {
    (void)data;
    switch (code) {
        case ASIC_EVT_PVR_ISP_OUTOFMEM: gDcPvrErr[0]++; break;
        case ASIC_EVT_PVR_OPB_OUTOFMEM: gDcPvrErr[1]++; break;
        case ASIC_EVT_PVR_TA_INPUT_ERR: gDcPvrErr[2]++; break;
        case ASIC_EVT_PVR_TA_INPUT_OVERFLOW: gDcPvrErr[3]++; break;
        default: gDcPvrErr[4]++; break;
    }
}
void DcPvrErr_Hook(void) {
    static const uint32_t ev[] = { ASIC_EVT_PVR_ISP_OUTOFMEM, ASIC_EVT_PVR_OPB_OUTOFMEM, ASIC_EVT_PVR_TA_INPUT_ERR,
                                   ASIC_EVT_PVR_TA_INPUT_OVERFLOW, ASIC_EVT_PVR_STRIP_HALT };
    for (int i = 0; i < 5; i++) {
        asic_evt_set_handler(ev[i], pvr_err_irq, NULL);
        asic_evt_enable(ev[i], ASIC_IRQ_DEFAULT);
    }
}
/* "PVR ISP0 OPB0 TA0/0 SH0 VB123K": error counts since boot, largest vertex buffer use (of 1 MB) */
void DcPvrErr_Line(char* buf, int n) {
    pvr_stats_t st;
    unsigned vb = 0;

    if (pvr_get_stats(&st) == 0) vb = (unsigned)(st.vtx_buffer_used_max / 1024);
    snprintf(buf, n, "PVR ISP%u OPB%u TA%u/%u SH%u VB%uK", (unsigned)gDcPvrErr[0], (unsigned)gDcPvrErr[1],
             (unsigned)gDcPvrErr[2], (unsigned)gDcPvrErr[3], (unsigned)gDcPvrErr[4], vb);
}
#endif
static void OnVBlank(uint32_t code, void* data) {
    (void)code; (void)data;
#ifdef DC_FLIP_LOG
    flip_log_vbl();
#endif
#ifdef DC_HITCH_LOG
    {
        static uint64_t sLast;
        uint64_t t = timer_us_gettime64();
        if (sLast != 0 && (u32)(t - sLast) > gDcVblMaxGapUs) gDcVblMaxGapUs = (u32)(t - sLast);
        sLast = t;
        gDcVblTimeUs[(sVblCounter + 1) & 7] = t;
    }
#endif
    ++sVblCounter;
    genwait_wake_one((void*)&sVblCounter);
    /* A wake from an IRQ only makes the thread ready; KOS doesn't reschedule until its next
       timer tick (10 ms). The game thread then started its frame 0-10 ms after the vblank,
       drifting against the tick until a frame missed its display slot (a 4-vblank frame
       every ~3.6 s at 20 fps). Switch to it now when its wait is over, unless a
       higher-priority thread (audio) is running. */
    if (sVblWaitTarget != 0 && sVblCounter >= sVblWaitTarget && sMainThread != NULL &&
        thd_current->prio >= sMainThread->prio) {
        thd_schedule_next(sMainThread);
    }
}

/* Vblanks per game frame, from the game's own R_UPDATE_RATE (set in Graph_Update).
   Gameplay runs at 3 (20 FPS, as on N64); the N64 logo, title setup, map select and
   tile-wipe transitions ask for 1 (60 FPS). Pinning everything to 3 made those
   screens run 3x longer than on N64 (the logo fade alone took 11.5 s). */
int gDcUpdateRate = 3;

static void WaitForVBlank(void) {
    int rate = gDcUpdateRate;

    if (rate < 1) {
        rate = 1;
    } else if (rate > 3) {
        rate = 3;
    }
    /* +3 = 20 FPS (matching N64 original), +2 = 30, +1 = 60, +0 = uncapped.
       The check and the wait must be atomic against the vblank IRQ: if the IRQ bumped
       the counter and woke waiters between the two, the wakeup was lost and the game
       slept out the whole timeout -- a 60 ms frame every few seconds. With IRQs off the
       IRQ can only land once this thread is blocked (genwait_wait keeps the per-thread
       IRQ state); the short timeout is just a safety net. */
    irq_mask_t old = irq_disable();
#ifdef DC_HITCH_LOG
    gDcWakeEntryVbl = sVblCounter - sLastVbl;
    gDcWakeLoops = 0;
#endif
    sVblWaitTarget = sLastVbl + rate;
#ifdef DC_PROFILE
    gDcProfInVblankWait = 1; /* dc_prof.c: samples here are idle, not game work */
#endif
    while (sVblCounter < sLastVbl + rate) {
#ifdef DC_HITCH_LOG
        gDcWakeLoops++;
#endif
#if KOS_VERSION_BELOW(2, 2, 3)
        genwait_wait((void*)&sVblCounter, NULL, 2, NULL);
#else
        genwait_wait((void*)&sVblCounter, NULL, 2);
#endif
    }
#ifdef DC_HITCH_LOG
    gDcWakeLateUs = (u32)(timer_us_gettime64() - gDcVblTimeUs[sVblCounter & 7]);
#endif

    sVblWaitTarget = 0;
#ifdef DC_PROFILE
    gDcProfInVblankWait = 0;
#endif
    sLastVbl = sVblCounter;
    irq_restore(old);
}

/* Present each frame on its own vblank. KOS starts the render as soon as the lists are in and
   flips at the first vblank after it finishes, so a frame shows up 2 or 3 vblanks after it
   started depending on how long its CPU work took. Where that work ends near a vblank (Deku
   Palace's sky: 30-45 ms) frames alternated 2 and 4 vblanks on screen at a steady 20 fps and
   slow motion juddered; the N64 shows every frame on the same retrace. Holding the submit
   until the vblank before the frame's slot (sLastVbl + rate - 1) makes the flip land on
   sLastVbl + rate whenever the render fits in one vblank.
   Heavy stretches whose CPU work already ends past that point (and whose render then misses
   the slot) still alternated; when 3 of the last 8 frames ran that late, every frame aims
   one vblank later instead (sPresentLate), an even extra 16 ms, until 8 frames in a row are
   early again. -DDC_NO_PRESENT_HOLD turns it off. */
static int sPresentLate;   /* 0: show on sLastVbl + rate; 1: on sLastVbl + rate + 1 */
static u8 sPresentLateHist; /* last 8 frames: 1 = CPU work ended past the hold point */
static int present_rate(void) {
    int rate = gDcUpdateRate;
    return rate > 3 ? 3 : rate;
}
static uint64_t sPresentHoldNs; /* this frame's hold: idle, kept out of the work/GPU timers */
static void PresentHold(void) {
    sPresentHoldNs = 0;
#ifndef DC_NO_PRESENT_HOLD
    const int rate = present_rate();

    if (rate < 2) return; /* 60 fps screens: every vblank is a slot */
    const int target = sLastVbl + rate - 1 + sPresentLate;
    const int late = (sVblCounter >= sLastVbl + rate - 1) ? 1 : 0;
    sPresentLateHist = (u8)((sPresentLateHist << 1) | late);
    if (__builtin_popcount(sPresentLateHist) >= 3) sPresentLate = 1;
    else if (sPresentLateHist == 0) sPresentLate = 0;
    const uint64_t holdT0 = timer_ns_gettime64();
    irq_mask_t old = irq_disable();
    sVblWaitTarget = target; /* OnVBlank switches to this thread when the wait is over */
#ifdef DC_PROFILE
    gDcProfInVblankWait = 1; /* dc_prof.c: idle, not game work */
#endif
    while (sVblCounter < target) {
#if KOS_VERSION_BELOW(2, 2, 3)
        genwait_wait((void*)&sVblCounter, NULL, 2, NULL);
#else
        genwait_wait((void*)&sVblCounter, NULL, 2);
#endif
    }
    sVblWaitTarget = 0;
#ifdef DC_PROFILE
    gDcProfInVblankWait = 0;
#endif
    irq_restore(old);
    sPresentHoldNs = timer_ns_gettime64() - holdT0;
#endif
}


#define MAX_TEX_SIZE 512
/* Staging capacity in texels. In-game textures are TMEM-bounded (tiny once
   padded) and the largest real user is the prerender-BG path: 320x240 padded
   to 512x256. The old 512x512 sizing wasted 256KB of main RAM we need back
   (KOS fs_vmu mallocs ~2x the save file transiently; we were right at the
   edge, 2026-09-04). Guards below fail loud if anything ever exceeds this. */
#define TEXBUF_TEXELS (512 * 256)
//512
u16 __attribute__((aligned(32))) sTexDataBuf[TEXBUF_TEXELS];
//u16 __attribute__((aligned(32))) sTexDataBuf16[MAX_TEX_SIZE * MAX_TEX_SIZE];

static u8 __attribute__((aligned(32))) sSwapBuf[256 * 256 * 2];
static u16 sTlutSwapBuf[256]; // 256 entries * 2 bytes max

/* Twiddle a 16bpp power-of-two texture into sSwapBuf and copy it to VRAM with store queues.
   Same layout as KOS's pvr_txr_load_ex(PVR_TXRLOAD_16BPP) (min(w,h)-sized twiddled squares
   one after another; checked against it for all sizes 8-256), which computes the index bit
   by bit per texel and writes 16 bits at a time to uncached VRAM: 22-52 ms for a frame that
   meets 40-60 new textures. Output is written in order, one 4x4 block (16 texels, one cache
   line) at a time. sSwapBuf is free here (conversion is done) and holds 256x256 texels. */
static void dc_txr_load16(const u16* src, pvr_ptr_t dst, u32 w, u32 h) {
    static u8 sCt[256]; /* even bits of a byte, compacted */
    u16* const buf = (u16*)sSwapBuf;
    u16* out = buf;
    u32 min = (w < h) ? w : h;
    u32 nb = (min / 4) * (min / 4);
    u32 squares = (w * h) / (min * min);

    if (sCt[255] == 0) {
        for (u32 i = 0; i < 256; i++) {
            u32 v = 0;
            for (u32 b = 0; b < 4; b++) v |= ((i >> (2 * b)) & 1u) << b;
            sCt[i] = (u8)v;
        }
    }
    for (u32 sq = 0; sq < squares; sq++) {
        u32 sx0 = (w > h) ? sq * min : 0;
        u32 sy0 = (h > w) ? sq * min : 0;
        for (u32 j = 0; j < nb; j++) {
            u32 jx = j >> 1;
            u32 by = ((u32)sCt[j & 0xFF] | ((u32)sCt[(j >> 8) & 0xFF] << 4)) * 4 + sy0;
            u32 bx = ((u32)sCt[jx & 0xFF] | ((u32)sCt[(jx >> 8) & 0xFF] << 4)) * 4 + sx0;
            const u16* p0 = src + by * w + bx;
            const u16* p1 = p0 + w;
            const u16* p2 = p1 + w;
            const u16* p3 = p2 + w;
            out[0] = p0[0]; out[1] = p1[0]; out[2] = p0[1]; out[3] = p1[1];
            out[4] = p2[0]; out[5] = p3[0]; out[6] = p2[1]; out[7] = p3[1];
            out[8] = p0[2]; out[9] = p1[2]; out[10] = p0[3]; out[11] = p1[3];
            out[12] = p2[2]; out[13] = p3[2]; out[14] = p2[3]; out[15] = p3[3];
            out += 16;
        }
    }
    pvr_txr_load(buf, dst, w * h * 2);
}

#define PACK_ARGB8888(r, g, b, a) \
    ((uint32_t)((uint8_t)(a) << 24) | ((uint8_t)(r) << 16) | ((uint8_t)(g) << 8) | (uint8_t)(b))

typedef struct __attribute__((packed, aligned(4))) vec3f_gl {
    float x, y, z;
} vec3f_gl;

typedef struct __attribute__((packed, aligned(4))) uv_float {
    float u, v;
} uv_float;

typedef struct __attribute__((packed)) color_uc_struct {
    unsigned char r, g, b, a;
} color_uc_struct; // RGBA order for PVR ARGB packed

typedef union color_uc {
    color_uc_struct array;
    unsigned int packed;
} color_uc;

typedef struct __attribute__((packed, aligned(4))) dc_fast_t {
    uint32_t flags;
    vec3f_gl vert;
    uv_float texture;
    color_uc color;
    unsigned int oargb;
} dc_fast_t;

// Geometry mode flags
static DC_HOT u32 sGeometryMode = 0;
static u8 sGeometryDirty = 0;
#define G_LIGHTING 0x00020000
#define G_TEXTURE_GEN 0x00040000
#define G_TEXTURE_GEN_LINEAR 0x00080000
#define G_FOG 0x00010000
// Lighting
#define MAX_LIGHTS 8
typedef struct {
    float r, g, b;
    float dir[3]; // normalized direction (for directional lights)
    /* F3DZEX2 point light (kc != 0): world-space position and the linear / quadratic
       attenuation bytes; used when the geometry mode has G_LIGHTING_POSITIONAL */
    int point;
    float pos[3];
    float kl, kq;
} PCLight;
#define G_LIGHTING_POSITIONAL 0x00400000        // Renamed to avoid conflict with N64's Light type

static PCLight sLights[MAX_LIGHTS];
static PCLight sAmbient = { 0.2f, 0.2f, 0.2f, { 0, 0, 0 } };
static int sNumLights = 0;

/* SF64-style matrix lighting. Built per light/matrix change; consumed via XMTRX
   FTRV in handle_vtx (3 passes: position MP, intensity COEFF, color COLOR).
   load_3x3/load_4x4 load C-rows as XMTRX columns, so transform(v)_i =
   dot(C-matrix column_i, v).
   - sCoeffMtx[component][light]: column i = obj-space dir of light i * recip127,
     so transform_vec3(RAW s8 normal)_i = cos_i (no per-vertex normalize).
   - sColorMtx[input][channel]: rows 0..2 = light0/1/2 RGB, row 3 = ambient RGB;
     transform_vec4((i0,i1,i2,1)) = (R,G,B,_).
   - sEnvMtx[component][lookat]: cols = obj-space lookat X/Y * recip127 (texgen). */
static float __attribute__((aligned(32))) sCoeffMtx[3][3];
static float __attribute__((aligned(32))) sColorMtx[4][4];
static float __attribute__((aligned(32))) sEnvMtx[3][3];
/* Second batch (only built/used when sNumLights > 3): up to 4 MORE directionals,
   no ambient. COEFF2 is 4x4 so one FTRV(normal, w=0) yields 4 cosines (.x..w);
   COLOR2 rows 0..3 = those 4 light colors. Lets the renderer reach the N64 max
   of 7 directional + 1 ambient (3+amb in batch 1, +4 in batch 2). */
static float __attribute__((aligned(32))) sCoeffMtx2[4][4];
static float __attribute__((aligned(32))) sColorMtx2[4][4];
static int sLightMtxDirty = 1;

// Lookat vectors for G_TEXTURE_GEN (stored from gSPLookAt)
static float sLookAtX[3] = { 1.0f, 0.0f, 0.0f };
static float sLookAtY[3] = { 0.0f, 1.0f, 0.0f };
static int sLookAtValid = 0;

#define G_MV_VIEWPORT 8
#define G_MV_LIGHT    10

static struct {
    float __attribute__((aligned(32))) modelview_stack[18][4][4];
    int modelview_stack_size;
    float __attribute__((aligned(32))) P_matrix[4][4];
    float __attribute__((aligned(32))) MP_matrix[4][4];
    float texture_scale_s; // from gSPTexture
    float texture_scale_t;
}  __attribute__((aligned(32))) rsp;

typedef struct {
    uint8_t r, g, b, a;
} RGBA;

// Exactly 32 bytes - one SH4 cache line
// Pre-transformed at VTX time: screen coords + inv_w ready for PVR
typedef struct __attribute__((aligned(32))) {
    float screen_x, screen_y; // 8 bytes: PVR-ready (viewport + ×2)
    float inv_w;              // 4 bytes: 1/w for PVR Z
    float u, v;               // 8 bytes: texture coords
    RGBA color;               // 4 bytes: vertex color/lighting
    u8 behind;                // 1 byte: w < NEAR_PLANE flag
    u8 fog;                   // 1 byte: "rsp fog" coefficient
    u8 guard;                 // 1 byte: outside the x/y guard band (needs clipping)
    u8 _pad[5];               // 5 bytes: padding to 32 (one SH4 cache line per vertex)
} LoadedVertex;

#define UCODE_MAX_VERTS 32
static LoadedVertex __attribute__((aligned(32))) sVertexBuffer[UCODE_MAX_VERTS];
/* Per loaded vertex: its emitted colour, offset colour and texture coordinates, valid
   while key matches the triangle's state key (emit state version + the per-triangle
   modifiers). A vertex is shared by several triangles; this skips recomputing it. */
typedef struct { u32 key, argb, oargb; float u, v; } EmitVtxCache;
static EmitVtxCache sEVC[UCODE_MAX_VERTS];
static DC_HOT u32 sEmitVer = 1;
u32 gDcEvcHit, gDcEvcMiss;
/* emit_triangle_fast's per-triangle setup (everything that depends on the draw state, not on
   the triangle). It ran for every triangle, about a fifth of the time spent emitting in
   Clock Town, though the state only changes between triangles when a display-list command
   other than a triangle or vertex load comes in. Cleared when a geometry command does not
   directly follow another (GEO_CHAIN in walk_dl_body), by the emit-cache rebuild, by the
   header resolve, and at frame start. -DDC_NO_TRI_SETUP rebuilds it for every triangle. */
static DC_HOT u8 sTriSetupOk;
/* A blended draw whose final alpha is identically 0 adds nothing to the screen: push_triangle
   drops its triangles before any texture work (tri_draw_invisible). The opening's Majora's
   Mask stays in the display list, faded out by PRIM alpha 0, through the whole Clock Town and
   inn part of the intro, and its 12 product-baked tiles (tile 1 scrolling) re-baked every
   third frame: ~4 bakes, ~10 ms a frame, for nothing on screen. Cached like the triangle
   setup (sInvisOk). -DDC_NO_INVIS_SKIP draws them. */
static u8 sInvisOk, sInvis;
/* Per-vertex light intensities (i0,i1,i2,1) between the COEFF and COLOR passes. */
static shz_vec4_t __attribute__((aligned(32))) sLightInten[UCODE_MAX_VERTS];
/* Batch-2 scratch (only used when sNumLights > 3): intensities (i3,i4,i5,i6) and
   the unclamped batch-1 RGB accumulator we add batch-2 onto before clamping once. */
static shz_vec4_t __attribute__((aligned(32))) sLightInten2[UCODE_MAX_VERTS];
static float __attribute__((aligned(32))) sLightAccum[UCODE_MAX_VERTS][3];
static DC_HOT uint8_t __attribute__((aligned(32))) sVertexClipCodes[UCODE_MAX_VERTS];
/* near-clip scratch — file-level statics (push_triangle is not reentrant) */
static LoadedVertex sClipSpare[16];
static LoadedVertex* sClipOutv[16];
// Clip-space coords — only needed for near-plane clipping (rare)
static float __attribute__((aligned(32))) sClipSpace[UCODE_MAX_VERTS][4];


float global_dummy[4] = {1.0f, 1.0f, 1.0f, 1.0f};
float global_combined[4];

#define MAX_TEXTURES TEX_HASH_SIZE
//static TextureCacheEntry __attribute__((aligned(32))) sTextureCache[MAX_TEXTURES];
//static int sTextureCacheSize = 0;

static struct __attribute__((aligned(64))) {
    TextureCacheEntry __attribute__((aligned(64))) pool[MAX_TEXTURES];
    TextureCacheEntry* hashmap[MAX_TEXTURES];
    uint32_t pool_pos;
} sTextureCache;

//static bool sTextureHidden[MAX_TEXTURES];

static u32 sCurTexAddr = 0;
static u32 sCurTexWidth = 0;
static u32 sCurTexFmt = 0;
static u32 sCurTexSiz = 0;

static DC_HOT u8 sDoAdd = 0;
/* Cycle 1 adds SHADE after the texture, (COMBINED) * PRIMITIVE + SHADE: Snowhead Temple's
   frosted ice hands (Z2_HAKUGIN room 0, DL_003680), the moon ending. The vertex colour
   multiplies the texture on the PVR, so the added shade darkened with it (grey-green hands
   where the N64 has bright frosted white). With this set the vertex colour drops the D term
   and each vertex's shade goes in the offset colour (oargb RGB, added after texturing; its
   alpha stays the vertex fog factor). Textured draws only: untextured polys have no offset. */
static u8 sShadeAdd = 0;

float sPrimColor[4] = { 1, 1, 1, 1 };
static float sEnvColor[4] = { 1, 1, 1, 1 };
/* Raw words of the colour/combine commands in force, for skipping exact repeats (DC_NO_REDUN_SKIP
   turns that off). Anything else that writes the colours or the mode must clear these. */
#ifndef DC_REDUN_NO_OML /* test switches: turn one kind of repeat-skip off */
#define DC_REDUN_NO_OML 0
#endif
#ifndef DC_REDUN_NO_COL
#define DC_REDUN_NO_COL 0
#endif
#ifndef DC_REDUN_NO_CC
#define DC_REDUN_NO_CC 0
#endif
static u64 sPrimKey = ~0ull, sEnvKey = ~0ull; /* (lod << 32) | colour; ~0 matches no command */
static u8 sCombineValid, sCombSame;
/* other modes L/H as of othermode_l_apply's last full run (sOmlApplied): everything it derives
   (blend, fog mode, depth, offset) depends on these two words only */
static u8 sOmlApplied;
static u32 sOmlAppliedL, sOmlAppliedH;
static float sPrimLodFrac = 0.0f;  // from gDPSetPrimColor lodfrac parameter

static DC_HOT struct {
    int a0, b0, c0, d0;
    int a1, b1, c1, d1;
    int aa0, ab0, ac0, ad0;  /* alpha mux values (separate from color) */
    int aa1, ab1, ac1, ad1;
    int uses_shade;
    int uses_prim;
    int uses_env;
    int uses_texture;
    int alpha_uses_texture;
} sCombinerState;

TileDescriptor sTiles[8];

/* What was most recently LOADED into each tile (LoadBlock / LoadTile), kept apart
   from sTiles[].width/height, which SetTileSize overwrites with the RENDER WINDOW.
   The two are not the same thing: the Triforce (object_triforce_spot) loads a
   64x64 I8 block and then sets a 32x16 window with a 64-texel wrap mask; the
   goddess aura sets a 64x32 window over a 64x64 load. On the RDP the wrap period
   is the mask and the row stride is the tile's `line`, so those draws sample the
   whole 64x64 image. Sizing the decode to the window instead reinterprets the
   first rows of a 64-wide image as 32-wide (scrambled) and wraps at 32.
   LoadBlock's SetTextureImage width is always 1, so its row width has to be
   derived from the render tile's line at SetTileSize time; LoadTile knows its
   rect explicitly. w == 0 -> unknown, only texels is valid. */
typedef struct { int w, h; u32 stride; u32 texels; } TileLoadExtent;
static TileLoadExtent sTileLoad[8];

/* What the last texture load put at each TMEM address (LoadBlock/LoadTile), so SetTile
   binds a tile to the data now in TMEM at its address. Tiles only borrowed from tile 7 or
   from a tile at the same address before, and otherwise kept an older pointer: GfxPrint's
   tile 2 (palette 1 glyphs of the debug font) still pointed at whatever the game had
   drawn through tile 2 earlier in the frame. */
typedef struct { u32 texAddr; u32 src_stride; TileLoadExtent load; u32 valid; } TmemLoad;
static TmemLoad sTmemLoad[512];

static void tmem_record_load(int tile) {
    TmemLoad* m = &sTmemLoad[sTiles[tile].tmem & 0x1FF];

    m->texAddr = sTiles[tile].texAddr;
    m->src_stride = sTiles[tile].src_stride;
    m->load = sTileLoad[tile];
    m->valid = 1;
}

/* The clamp the PVR should use on one axis. The RDP clamps at the tile's edge and wraps at the
   mask inside it, so a clamp tile wider than its mask period repeats the texture until that
   edge: the full moon's far side (gMoonDL) sets a CLAMP 128-texel tile over a 64-texel mask,
   and the PVR clamping at the decoded 64 texels smeared the edge texels over a third of the
   moon. The decode already keeps one period (handle_settilesize); the header must repeat it.
   -DDC_TILE_RAW_CLAMP: the old way. */
static inline u32 tile_eff_cm(u32 cm, u32 mask, u32 ul, u32 lr) {
#ifndef DC_TILE_RAW_CLAMP
    if ((cm & G_TX_CLAMP) && mask > 0 && mask < 11) {
        int w = (((int)lr - (int)ul) >> 2) + 1;

        if ((1 << mask) < w) cm &= ~(u32)G_TX_CLAMP;
    }
#endif
    return cm;
}

/* Texels per TMEM row for a tile's `line` (64-bit words per row). 32-bit textures
   are split across the TMEM halves, so their line counts 2 bytes per texel. */
static inline int tile_line_texels(u32 line, u32 siz) {
    switch (siz) {
        case G_IM_SIZ_4b:  return (int)line * 16;
        case G_IM_SIZ_8b:  return (int)line * 8;
        case G_IM_SIZ_16b: return (int)line * 4;
        default:           return (int)line * 4;
    }
}
static TextureCacheEntry* sCurrentboundTexture = NULL;
static int sCurrentTexWidth = 1;
static int sCurrentTexHeight = 1;
static DC_HOT float sCurrentUls = 0;
static float sCurrentUlt = 0;
static DC_HOT int sEmitCacheDirty = 1;   /* emit-invariant cache (see emit_cache_rebuild) */
static DC_HOT int sCombCacheDirty = 1;   /* combiner part of that cache: combine mode, prim/env colour */
static u32 sCcVer = 1;
/* Recoloured textures: for combiners that blend two constant colours by the texture,
   (A - B) * TEX + B with A, B = prim/env, the blend is baked into a copy of the texture
   (each texel B + (A - B) * texel, per channel, alpha kept) and the draw uses white vertex
   colour without the offset colour. The PVR cannot subtract, and the offset-colour path
   (sDoAdd) clamped channels where A < B: Tael came out red instead of purple, and the
   opening area's walls collapsed to flat env green. sTexRecolor is the active key (0 =
   none); it is part of the texture cache key. */
static DC_HOT u32 sTexRecolor;
/* How the recoloured texture is used (recolor_key_now): 1 = cycle 0's colour is baked in
   (the vertex colour is cycle 1 with COMBINED = 1), 2 = the final colour is baked in
   (vertex colour white), 3 = the colour never reads the texture, so its RGB is baked to
   white and only its alpha is used. */
static int sRecolorMode, sRecolorModeNow;
/* sRecolorActive: the render tile is bound to a recoloured texture (modes 1/2 live in
   their own slot pool, recolor_texture; mode 3 in the main cache). Only then do the
   combiner overrides apply; with no slot free the draw keeps the offset-colour path.
   sGetTexRecolor: the recolour key get_texture applies (mode 3, render tile only). */
static int sRecolorActive;
static u32 sGetTexRecolor;
static TextureCacheEntry* recolor_texture(int t);
/* Two-texture product draws (see product_texture): the combiner multiplies one
   texture by the other (decals: TEXEL1 * TEXEL0, the spotlight's TEXEL0_A *
   TEXEL1_A). The two-pass PVR path can only lerp, so these are baked into one
   texture on the CPU. sProdWanted: the combiner qualifies; sProdActive: the
   render tile is bound to a baked texture (the two-pass path is then off). */
static int sProdWanted, sProdActive;
static TextureCacheEntry* product_texture(void);
static u8 sProdMulPass; /* see the product bake */
static u8 sProdMulEq;   /* ... alpha-tested with holes: pass 2 only where pass 1 wrote depth */
static void prod_invalidate(u32 lo, u32 hi);
static void prod_flush(void);
static float sRecolorA[3], sRecolorB[3];            /* bumped whenever a combiner input changes (get_combiner_color's plan) */

static u32 sOtherModeL = 0;
static u32 sOtherModeH = 0;

// Map N64 texture filter (otherModeH bits 13:12) to PVR filter
static inline int pvr_tex_filter(void) {
    int filt = (sOtherModeH >> 12) & 0x3;
    return (filt == 0) ? PVR_FILTER_NEAREST : PVR_FILTER_BILINEAR;
}
static int sBlendingEnabled = 1;
static int sTlutType = 0;
static u16 __attribute__((aligned(32))) sTLUT[256];
static int sTlutFromNativeMemory = 0;
static DC_HOT float sCurrentTexUScale = 1.0f;
static float sCurrentTexVScale = 1.0f;

static inline u32 tex_hash(u32 addr, u32 width, u32 height) {
    u32 v = addr;
    v ^= v >> 16;
    v *= 0x45d9f3b;
    v ^= v >> 16;
    v ^= width | (height << 8);
    return v & (TEX_HASH_SIZE - 1);
}

static int find_texture_cache_index(TexHandle texID);

static TextureCacheEntry* get_texture(u32 addr, u32 fmt, u32 siz, u32 width, u32 height, u32 line, u32 cms, u32 cmt, u32 palette,
                          u32 src_stride);
static void get_texture_uv_scale(TextureCacheEntry* texID, float* u_scale, float* v_scale);

/* Mark any cached texture at this RAM address as dirty.
   Called from game code (e.g. Font_LoadChar) when data at an address
   is overwritten.  Next get_texture for this address will re-decode. */
void gfx_texture_cache_invalidate(void* addr) {
    u32 phys = (u32)(uintptr_t)addr;

    /* Bust the fast path so get_texture doesn't short-circuit */
    if (sLastTexAddr == phys)
        sLastTexAddr = 0;

    /* Every entry at this address, not just the first: a CI texture gets one entry
       per palette it was drawn with, and any of them can match a later lookup. */
    for (int i = 0; i < sTextureCache.pool_pos; i++) {
        if (sTextureCache.pool[i].addr == phys) {
            sTextureCache.pool[i].dirty = 1;
        }
    }

    /* Mark any tile referencing this address as needing re-resolve */
    for (int i = 0; i < 8; i++) {
        if (sTiles[i].texAddr == phys)
            sTiles[i].texDirty = 1;
    }
    prod_invalidate(phys, phys + 1);
}

/* Every cached texture whose source lies in [addr, addr + size). Called after DMA writes
   into RAM (src/linux/reimpl.c): game code reuses buffers for different textures (font
   glyphs, name-entry characters, icons) and the cache is keyed by address. */
void gfx_texture_cache_invalidate_range(void* addr, size_t size) {
    u32 lo = (u32)(uintptr_t)addr;
    u32 hi = lo + (u32)size;

    if (size == 0) {
        return;
    }
    prod_invalidate(lo, hi);
    if (sLastTexAddr >= lo && sLastTexAddr < hi) {
        sLastTexAddr = 0;
    }
    for (int i = 0; i < sTextureCache.pool_pos; i++) {
        u32 a = sTextureCache.pool[i].addr;

        if (a >= lo && a < hi) {
            sTextureCache.pool[i].dirty = 1;
        }
    }
    for (int i = 0; i < 8; i++) {
        u32 a = (u32)(uintptr_t)pc_resolve_addr(sTiles[i].texAddr);

        if (a >= lo && a < hi) {
            sTiles[i].texDirty = 1;
        }
    }
}

static DC_HOT float s2DDepth = 200.0f;//0.000001f;
#define OVERLAY_Z_START 200.0f
//0.000001f
#define OVERLAY_Z_STEP  0.01f
//0.0000005f

/* Cached PVR polygon headers - rebuilt only when state changes */
static pvr_poly_hdr_t __attribute__((aligned(32))) sPvrHdrCol;
static pvr_poly_hdr_t __attribute__((aligned(32))) sPvrHdrTex;
static pvr_poly_hdr_t __attribute__((aligned(32))) sPvrHdrNoDepthCol;  /* 2D untextured (fillrect) */
static TexHandle sPvrHdrTexId = 0;
static int sPvrColDirty = 1;
static int sPvrTexDirty = 1;
DC_HOT pvr_dr_state_t sDrState;
DC_HOT int sPvrCurrentList = PVR_LIST_OP_POLY;
DC_HOT u32 sPvrFrameBytes = 0;
/* EXPERIMENT: start of the POLY_XLU display-list buffer, set by graph.c each
   frame. walk_dl forces the OP->TR switch when a branch targets it, so the
   opaque/translucent split is driven by the game's own DL buffers instead of
   per-render-mode blend detection. */
Gfx* gXluDLStart = NULL;
/* Set/cleared by walk-time 'BLND'/'PBG1'/'PBG0' markers that z_play.c brackets
   the frozen-world pause backdrop with. The backdrop and the perspective 3D
   pause menu share the PVR depth buffer, and the near scene floor would
   out-depth (occlude) the menu panels; squash the backdrop's depth into a far
   band so all of it sorts behind the whole menu, preserving the world's own
   relative ordering (monotonic scale). Must be a WALK-time flag, not a build-
   time global: the DC renderer parses the DL deferred, after z_play returns. */
/* Pause backdrop / menu depth strategy (DC): the frozen-world backdrop and the
   perspective 3D pause menu share the PVR depth buffer. Rather than squash the
   world DOWN behind the menu (which compresses its wide 1/w range into a tiny
   low-precision band and wrecks the world's own sorting), leave the world at
   NORMAL depth (sorts correctly, just like gameplay) and bias the MENU UP into
   near depth bands so it always wins. Walk-time markers bracket each region:
     'PBG1'/'PBG0'  = backdrop region (now only gates the dim, below)
     'PD'+level     = backdrop brightness (dim)
     'MEN1'/'MEN0'  = menu pages   -> near band (over the world)
     'UIN1'/'UIN0'  = UI overlay   -> nearer band (over the pages), fixes the
                                      pre-existing labels-under-pages bug
   All still sit below the 2D HUD (s2DDepth*1e6 ~2e8). Scales are monotonic so
   each region keeps its own internal ordering. */
static u8 sPauseBackdropZ = 0;
static u8 sPauseBackdropDim = 255; /* backdrop brightness 0..255; set by 'PD'+level marker */
/* Nearest 3D depth (largest 1/w) emitted so far THIS frame; reset per frame.
   A translucent fill deferred out of the OPA phase is placed just in front of
   it (see handle_fillrect). */
static DC_HOT float sFrameMaxZ = 0.0f;
static int sStarBracket; /* between 'STR1' and 'STR0' (z_kankyo.c stars) */
/* Depth for blended, non-z-tested geometry drawn during the OPA phase (the skybox in
   fog/night scenes, e.g. the Lost Woods intro). It is deferred to the TR list, which the
   PVR draws after all OP geometry, so at its own 1/w it covered the whole world. On the
   N64 it is drawn first and the world paints over it: place it just above the background
   plane (depth 0), increasing in submission order, and depth-test it. */
#define SKY_Z_START 1.0e-7f

/* Pause backdrop. The N64 saves the frame that opens the pause menu and draws it behind
   the menu; the PVR can't read its framebuffer back, so that frame is rendered into a
   texture instead (z_play.c sets gDcPauseCaptureReq on it) and the 'PBGT' marker draws
   the texture full-screen while the menu is open. Freed when a frame draws without it. */
#define PAUSECAP_TEX_W 1024
#define PAUSECAP_TEX_H 512
int gDcPauseCaptureReq;
static pvr_ptr_t sPauseCapTex;
static int sPauseCapValid, sPauseCapUsed, sPauseCapThisFrame;

/* Motion blur (Play_DrawMotionBlur: Song of Time, Song of Soaring, transformations, boss
   intros, the Stone Tower flip). The N64 blends its saved previous image over the world at
   R_MOTION_BLUR_ALPHA and saves the result, before the HUD is drawn. The PVR can't read its
   framebuffer back, so a blur frame renders as two scenes, split at the 'MBLR' marker z_play
   puts where the N64 does it (motion_blur_split):
     scene 1, into texture sMbTex[sMbCur]: the world, then the previous result at the alpha;
     scene 2, to the screen: that texture full-screen, then the rest of the list (the HUD).
   The two 1024 x 512 RGB565 textures (2 MB of VRAM) exist only while blur is on.
   gDcMotionBlurAlpha is set by z_play for the frame being drawn: -1 off, 0 save only (the
   first blur frame), 1..255 blend. -DDC_MOTION_BLUR=0 leaves blur off. */
#ifndef DC_MOTION_BLUR
#define DC_MOTION_BLUR 1
#endif
#define MBLUR_TEX_W 1024
#define MBLUR_TEX_H 512
int gDcMotionBlurAlpha = -1;
int gDcMotionBlurNoSave; /* test only (DC_TEST_MBLUR): blend without saving */
static pvr_ptr_t sMbTex[2];
static int sMbCur, sMbPrevValid, sMbThisFrame, sMbSplitDone, sMbAlpha;
static void motion_blur_split(void);
static DC_HOT float sSkyZ = SKY_Z_START;
static u8 sPauseMenuNear = 0;
static u8 sPauseUINear = 0;
#define PAUSE_MENU_ZSCALE 256.0f
#define PAUSE_UI_ZSCALE   4096.0f
/* Draw-order tiebreak inside the menu bands. The page surface, its icons/text
   quads, and the map layers are COPLANAR: on N64 the later draw wins at equal
   depth; PVR sorts opaque purely by depth, so they z-fight. Bump each successive
   batch's depth by a tiny proportional step (so genuinely different depths —
   face vs face, Link's limbs — can't be reordered) and reset per page. */
static u32 sMenuLayer = 0;
/* Explicit tier: 0 = a face's SURFACE (background sections), 1 = its CONTENTS.
   Set by walk-time markers 'PS '+n (surface start) / 'PG '+n (contents start)
   emitted around every page's DrawPageSections in BOTH DrawPages blocks (block
   1 = non-active faces, block 2 = the ACTIVE face). A counter threshold was not
   enough: the active face is drawn only in block 2, after block 1 has already
   run the counter high, so its surface and contents landed in the same tier. */
static u8 sMenuContent = 0;
/* 1e-4 was enough face-on but lost to the PVR's per-pixel 1/w interpolation
   rounding on oblique/moving faces (steep depth gradient across the quad):
   coplanar overlay pixels landed on the wrong side of the compare. 1e-3 per
   layer + a fixed surface->content gap (MENU_CONTENT_BASE) keeps the margin
   above that rounding while staying far below real face/limb depth deltas. */
/* The depth-space bump is now only a hair for contents-vs-contents ties (cursor
   over icon); surface-vs-contents separation is GEOMETRIC (MENU_CONTENT_ZOFF,
   applied in handle_vtx). A big depth margin bled contents through the
   neighboring face along their shared edge (HW: 'right side of a panel'). */
#define MENU_LAYER_EPS    1e-4f
#define MENU_CONTENT_BASE 8
#define MENU_CONTENT_ZOFF 0.75f /* page-local units toward the camera */
static u32 sDbgFastEmit = 0, sDbgClipEmit = 0;
static u32 sDbgVtxIn = 0;     /* vertices transformed by handle_vtx */
static DC_HOT u32 sDbgEmits = 0;     /* emit_triangle_fast calls (after the affine-shade split) */
static DC_HOT u32 sDbgTriIn = 0;   /* triangles entering push_triangle (pre-cull) */
/* Per-triangle counters only the profiler, the debug overlay and the boot trace read. */
#if defined(DC_PROFILE) || defined(DC_DEBUG_INFO) || defined(DC_BOOT_TRACE)
#define DBG_TRICOUNT(x) (x)
#else
#define DBG_TRICOUNT(x) ((void)0)
#endif
#ifdef DC_PROFILE
static int sProfInRoom;
static u32 sProfRoomCmd[256]; /* commands inside room meshes, by opcode */
extern volatile int gDcProfInRoom; /* dc_prof.c: room-mesh samples by category */
u32 gDcProfRoomUs, gDcProfRoomTris; /* this frame: room-mesh DLs (segment 3), see walk_dl */
u32 gDcProfRoomDirect, gDcProfRoomClip; /* of those: fast path straight to the TA / clipped */
static u32 sProfTris0;
static int sProfCand, sProfCandOk;
static u32 sProfCandWhy; /* reasons a replay could not serve the current candidate (bits below) */
u32 gDcProfCandTris, gDcProfCandOkTris;
u32 gDcProfWhyTris[12];  /* triangles in candidates blocked by each reason */
u32 gDcProfV2Tris;       /* blocked only by PT/TR buffering, lighting, clipping, matrices, moveword */
enum { WHY_MTX, WHY_MOVEWORD, WHY_MOVEMEM, WHY_CLIP, WHY_LIGHT, WHY_TEXRECT, WHY_PT, WHY_TR, WHY_NONAFFINE,
       WHY_MTEX, WHY_ZCONST, WHY_OTHER };
extern GfxPool gGfxPools[2];
static inline int prof_in_pool(const void* p) {
    return (uintptr_t)p >= (uintptr_t)&gGfxPools[0] && (uintptr_t)p < (uintptr_t)&gGfxPools[2];
}
#define PROF_CAND_BAD() (sProfCandOk = 0)
#define PROF_CAND_WHY(w) (sProfCandOk = 0, sProfCandWhy |= 1u << (w))
#else
#define PROF_CAND_BAD() ((void)0)
#define PROF_CAND_WHY(w) ((void)0)
#endif
static u32 sDbgPolyOP = 0, sDbgPolyTR = 0, sDbgPolyPT = 0;
static int sPvrOnTrList = 0;   /* 1 = already switched to TR list this frame */
static DC_HOT int sIsOrtho = 0;      /* 1 = projection is orthographic (overlay/2D) */
static int sPvrOnPtList = 0;   /* 1 = already switched to PT list this frame */
static DC_HOT int sPvrNeedHeader = 1; /* 1 = must submit header before next vertices */
static int sPvrScisX1 = 0, sPvrScisY1 = 0, sPvrScisX2 = DC_FB_W, sPvrScisY2 = DC_FB_H;
/* Scissor smaller than the screen. The PVR's user clip works in 32-pixel tiles, so on top
   of it 2D (ortho) triangles that cross a scissor edge are clipped in software and
   rectangles are trimmed, as the RDP does per pixel (the three-day clock's sun and moon
   are cut at the ends of the arc). World geometry keeps the tile clip only. */
static DC_HOT int sScisActive = 0;

/* ---- Multi-texture pass 2 buffering ----
   When the combiner references TEXEL1 (e.g. ground detail blend), we render
   pass 1 normally with tile 0, then buffer pass 2 vertices (tile 1 UVs,
   env_alpha blend) and flush them onto the TR list later. */
typedef struct {
    float x, y, z;
    float u, v;                     /* tile 1 UVs (fire/detail) */
    float u0, v0;                   /* tile 0 UVs (mask/base) */
    u32 argb;
    u32 oargb;
} MtxVert;

typedef struct {
    int start, count;
    TextureCacheEntry* texID;       /* tile 1 (fire/detail) */
    int padW, padH;
    u32 cms, cmt;
    TextureCacheEntry* tex0;        /* tile 0 (mask/base) */
    int pad0W, pad0H;
    u32 cms0, cmt0;
    int needs_stencil;              /* 1 = alpha depends on texture (fire mask) */
    int mask_tex1;                  /* 1 = the silhouette is tile 1, detail is tile 0 */
    int fog;                        /* geometry had G_FOG: fog the pass-2 layers too */
    int mul;                        /* product pass: DESTCOLOR x tile 1 (sProdMulPass) */
    int mul_eq;                     /* ... with an EQUAL depth test (sProdMulEq) */
    int sx1, sy1, sx2, sy2;         /* scissor (PVR user clip) in effect when captured */
} MtxBatch;

#define MAX_MTX_VERTS   4096
#define MAX_MTX_BATCHES 160
static MtxVert  sMultiTexVerts[MAX_MTX_VERTS];
static MtxBatch sMultiTexBatches[MAX_MTX_BATCHES];
static int sMultiTexVertCount  = 0;
static int sMultiTexBatchCount = 0;
static DC_HOT int sMultiTexEnabled    = 0;  /* set by parse_combiner */

/* Texture substitution values for combiner evaluation.
   Default 1.0 = "texture present, PVR handles sampling via MODULATEALPHA".
   Set to 0.0 to evaluate what the combiner produces WITHOUT that texture.
   Used by multi-tex texrect path to decompose 2-cycle combiners into
   per-texture contributions that can be rendered in separate passes. */
static float sTexSubst0 = 1.0f;
static float sTexSubst1 = 1.0f;

/* ---- Punch-through (PT) deferred buffer ----
   Alpha-test-only geometry is buffered here during the frame and flushed
   onto PVR_LIST_PT_POLY after TR is finished, respecting PVR list order. */
typedef struct {
    int start, count;
    pvr_poly_hdr_t hdr;  /* compiled header for this batch */
    int sx1, sy1, sx2, sy2; /* scissor (PVR user clip) in effect when captured */
} PtBatch;

#define MAX_PT_VERTS   6144
#define MAX_PT_BATCHES 256
static MtxVert  sPtVerts[MAX_PT_VERTS];
static PtBatch  sPtBatches[MAX_PT_BATCHES];
static int sPtVertCount   = 0;
static int sPtBatchCount  = 0;
static DC_HOT int sPtBuffering   = 0;  /* 1 = currently buffering for PT instead of submitting */

/* ---- Translucent (TR) deferred buffer ----
   Blended geometry is buffered here during the frame and flushed onto
   PVR_LIST_TR_POLY at end of frame, so OP is NEVER finished mid-frame and
   opaque geometry that follows a blend in DL order still lands on OP. Replaces
   the old one-way pvr_ensure_tr_list() switch (kept only as overflow fallback).
   ~221KB at 6144 MtxVert; covers ~2048 deferred TR triangles/frame. */
typedef struct {
    int start, count;
    pvr_poly_hdr_t hdr;  /* compiled header for this batch */
    int is_mod;          /* lens bracket: 1 = textured modifier batch, 2 = untextured */
    int sx1, sy1, sx2, sy2; /* scissor (PVR user clip) in effect when captured */
} TrBatch;

#define MAX_TR_VERTS   6144
#define MAX_TR_BATCHES 256
static MtxVert  sTrVerts[MAX_TR_VERTS];
static TrBatch  sTrBatches[MAX_TR_BATCHES];
static int sTrVertCount   = 0;
static int sTrBatchCount  = 0;
/* Deferred-vertex cutoffs. An opaque full-screen fill in the OPA phase covers everything
   drawn before it on the N64 (no Z test), but the PVR draws the deferred buffers (multitex
   pass 2, PT, TR) after all of OP, on top of the fill. Snowhead's sky: its skybox type has
   no textures and Environment_DrawSkyboxFilters paints it out with the fog colour at full
   alpha; the deferred sky pass drew black over that. Vertices before the cutoff are dropped
   at flush. */
static int sMtxCut = 0, sPtCut = 0, sTrCut = 0;
static inline void defer_apply_cut(int* start, int* count, int cut) {
    const int end = *start + *count;
    if (end <= cut) { *count = 0; return; }
    if (*start < cut) { *count = end - cut; *start = cut; }
}
static DC_HOT int sTrBuffering    = 0;  /* 1 = buffering blended geometry for deferred TR */

/* ---- Lens of Truth state (see the lens block before draw_texrect) ----
   The mask texrect arms the circle; 'BLND'/'LNS1'..'LNS0' DL sentinels
   (emitted by Actor_DrawLensActors) bracket the lens-actor draws. Bracketed
   geometry is forced onto the deferred TR buffer with MODIFIER-affected
   headers (param set 2 = hidden); a screen-space circle volume on the TR_MOD
   list then masks ONLY that geometry, per pixel -- world geometry, the PT
   cutouts and the multitex passes are untouched (the earlier depth-prime
   approach poisoned the shared depth buffer for the whole PT/TR phase). */
static pvr_ptr_t sLensVisTexPvr = NULL;   /* baked visible window (shroud/glasses) */
static u32 sLensVisSrc = 0;               /* texAddr the bake came from */
/* bake staging borrows sTexDataBuf (idle at texrect time) -- RAM is too tight
   for a dedicated 32KB buffer (newlib Balloc abort at the title screen, 2026-09-04) */
static u32 sLensLog = 0;                  /* capped diagnostics */
static u32 sPrimDepthZ = 0xFFFF;          /* last G_SETPRIMDEPTH z (0 = nearest) */
static float sLensRadTex = 60.0f;         /* circle radius in window texels (measured at bake) */
static int sLensBracket = 0;              /* inside the LNS1..LNS0 actor bracket */
static int sLensMaskSeen = 0;             /* a lens mask texrect armed this frame */
static int sLensShow = 0;                 /* 1 = SHOW_ACTORS polarity (visible INSIDE circle) */
static int sLensVolNeeded = 0;            /* emit the TR_MOD circle volume this frame */
static float sLensCx, sLensCy, sLensRx, sLensRy;  /* circle in screen coords */

static void pvr_rebuild_col_header(void);
static void pvr_rebuild_tex_header(TextureCacheEntry* entry);
static void pvr_submit_quad_col(float x0, float y0, float x1, float y1, float z, u32 argb);
static void pvr_submit_quad_tex(float x0, float y0, float x1, float y1, float z,
                                float u0, float v0, float u1, float v1, u32 argb, int flip);
/* Offset colour of the textured quads pvr_submit_quad_tex and tr_defer_quad_2d emit (0 = none):
   a texrect whose combiner ends in + ENV or + PRIM sets it around its own quad (see
   draw_texrect_impl); its header then enables the offset colour. */
static u32 sQuadOargb;

/* set PVR vertex fog color register */
static void pvr_vertfog_color(float a, float r, float g, float b) {
    PVR_SET(0x0B4, PVR_PACK_COLOR(a, r, g, b));
}

static inline u32 vismono_argb(u32 argb);
/* Write the vertex-fog colour register from sFogColor (VisMono-baked). The
   fog colour is a GLOBAL register that hardware vertex fog lerps toward, so
   the pause-backdrop per-vertex dim never reaches fogged pixels: distant
   terrain and the multitex second pass (fogged again, weight = blend) showed
   the undimmed fog colour (orange patches at dusk). Dim it here for the
   backdrop. There is one fog colour per frame and it is set at the top of
   Play_Draw, BEFORE the PBG1/PD markers, so the PD handler calls this again
   once the dim level is known; the menu draws with G_FOG off. */
/* The fog colour the register gets (0x00RRGGBB); also the product fog pass's colour. */
static u32 pvr_fog_rgb_now(void) {
    u32 fog = vismono_argb(0xFF000000u |
                           ((u32)(u8)(sFogColor[0] * 255.0f) << 16) |
                           ((u32)(u8)(sFogColor[1] * 255.0f) << 8) |
                            (u32)(u8)(sFogColor[2] * 255.0f));
    u32 r = (fog >> 16) & 0xFF, g = (fog >> 8) & 0xFF, b = fog & 0xFF;
    if (sPauseBackdropZ && sPauseBackdropDim < 255) {
        u32 d = sPauseBackdropDim;
        r = r * d / 255u; g = g * d / 255u; b = b * d / 255u;
    }
    return (r << 16) | (g << 8) | b;
}

static void pvr_fog_register_update(void) {
    u32 rgb = pvr_fog_rgb_now();

    pvr_vertfog_color(sFogColor[3], ((rgb >> 16) & 0xFF) * (1.0f / 255.0f), ((rgb >> 8) & 0xFF) * (1.0f / 255.0f),
                      (rgb & 0xFF) * (1.0f / 255.0f));
}

/* PVR user tile clip  */
static void pvr_submit_user_clip(int x1, int y1, int x2, int y2) {
    uint32_t __attribute__((aligned(32))) clip[8] = {0};
    clip[0] = 0x20000000; /* User tile clip command (param type 1) */
    clip[4] = x1 / 32;
    clip[5] = y1 / 32;
    clip[6] = (x2 > 0 ? x2 - 1 : 0) / 32;
    clip[7] = (y2 > 0 ? y2 - 1 : 0) / 32;
    SHZ_PREFETCH(clip);
    shz_sq_memcpy32_1(pvr_dr_target(sDrState), clip);
    sPvrFrameBytes += 32;
}

static void glyph_cache_flush(void);
void flush_texture_cache_external(void) {
    printf("\n\n!!! TEXTURE CACHE WIPED !!!\n\n");

    for (int i = 0; i < sTextureCache.pool_pos; i++) {
        if (sTextureCache.pool[i].id && !sTextureCache.pool[i].pad[0]) {
            pvr_mem_free(sTextureCache.pool[i].id);
        }
    }

#ifdef DC_WIPE_TRACE
    printf("WIPE: freed %d entries, vram free %u\n", sTextureCache.pool_pos, (unsigned)pvr_mem_available());
#endif
    glyph_cache_flush();
#ifdef DC_WIPE_TRACE
    printf("WIPE: glyphs\n");
#endif
    prod_flush();
#ifdef DC_WIPE_TRACE
    printf("WIPE: prod, vram free %u\n", (unsigned)pvr_mem_available());
#endif
    memset(&sTextureCache, 0, sizeof(sTextureCache));

    sLastTexAddr = 0;
    sLastTexResult = 0;

    // Clear stale texture IDs and mark all tiles dirty for lazy re-resolve.
    for (int i = 0; i < 8; i++) {
        sTiles[i].texture = NULL;
        if (sTiles[i].texAddr != 0 && sTiles[i].width > 0 && sTiles[i].height > 0)
            sTiles[i].texDirty = 1;
    }
    sCurrentboundTexture = NULL;
    sPvrColDirty = 1;
    sPvrTexDirty = 1;
    sPvrHdrTexId = 0;
}

static void flush_texture_cache(void) {
    // Drain any buffered triangles BEFORE deleting textures —
    // they reference sCurrentboundTexture which is about to be freed.
    flush_triangles();

    for (int i = 0; i < sTextureCache.pool_pos; i++) {
        if (sTextureCache.pool[i].id && !sTextureCache.pool[i].pad[0]) {
            pvr_mem_free(sTextureCache.pool[i].id);
        }
    }

    glyph_cache_flush();
    prod_flush();
    memset(&sTextureCache, 0, sizeof(sTextureCache));

    sLastTexAddr = 0;
    sLastTexResult = 0;

    // Clear stale texture IDs and mark all tiles dirty for lazy re-resolve.
    for (int i = 0; i < 8; i++) {
        sTiles[i].texture = NULL;
        if (sTiles[i].texAddr != 0 && sTiles[i].width > 0 && sTiles[i].height > 0)
            sTiles[i].texDirty = 1;
    }
    sCurrentboundTexture = NULL;
    sPvrColDirty = 1;
    sPvrTexDirty = 1;
    sPvrHdrTexId = 0;
}

static void resolve_tile_texture(int tile) {
    if (!sTiles[tile].texDirty) return;
    sTiles[tile].texDirty = 0;
    sGetTexRecolor = 0;
    /* A recoloured two-texture lerp (cycle 1 recolours COMBINED = lerp(TEX0, TEX1)):
       the second texture needs the same recolour as the first. */
    if (tile == 1 && sRecolorActive && sRecolorMode == 2) {
        TextureCacheEntry* pe = recolor_texture(1);

        if (pe) {
            sTiles[tile].texture = pe;
            return;
        }
    }
    if (tile == G_TX_RENDERTILE) {
        TextureCacheEntry* pe;
        int wasActive = sRecolorActive;

        {
            const u8 wasMul = sProdMulPass;

            sProdMulPass = sProdMulEq = 0;
            pe = sProdWanted ? product_texture() : NULL;
            if (sProdMulPass != wasMul) { /* base-pass fog and alpha differ */
                sPvrTexDirty = 1;
                sPvrColDirty = 1;
                sPvrNeedHeader = 1;
            }
        }

        sProdActive = (pe != NULL);
        sRecolorActive = 0;
        if (pe) {
            sTiles[tile].texture = pe;
            sPvrTexDirty = 1;
            sEmitCacheDirty = 1;
            sCombCacheDirty = 1;
            /* plan unaffected: recolour overrides apply at evaluation */
            return;
        }
        if (sTexRecolor && sRecolorMode != 3) {
            pe = recolor_texture(0);
            if (pe) {
                sRecolorActive = 1;
                if (!wasActive) sTiles[1].texDirty = 1;
                sTiles[tile].texture = pe;
                sPvrTexDirty = 1;
                sEmitCacheDirty = 1;
                sCombCacheDirty = 1;
                /* plan unaffected: recolour overrides apply at evaluation */
                return;
            }
        } else if (sTexRecolor) {
            sGetTexRecolor = sTexRecolor;
            sRecolorActive = 1;
        }
        if (wasActive != sRecolorActive) {
            sTiles[1].texDirty = 1;
            sEmitCacheDirty = 1;
            sCombCacheDirty = 1;
            /* plan unaffected: recolour overrides apply at evaluation */
        }
    }
    u32 texAddr = sTiles[tile].texAddr ? sTiles[tile].texAddr : sCurTexAddr;
    TextureCacheEntry* entry = get_texture(
        texAddr, sTiles[tile].fmt, sTiles[tile].siz,
        sTiles[tile].width, sTiles[tile].height,
        sTiles[tile].line, sTiles[tile].texCms, sTiles[tile].texCmt,
        sTiles[tile].palette, sTiles[tile].src_stride);
    sTiles[tile].texture = entry;
}

static u32 sTlutSum; /* sum of sTLUT[], kept up to date by handle_loadtlut (its only writer) */
static u32 compute_tlut_checksum(void) {
    return sTlutSum;
}

static u16 ia16_to_rgba16(u16 p) {
    u8 i = ((p >> 8) & 0xFF) >> 4;
    i &= 0xf;
    u8 a = (p & 0xFF) >> 4;
    a &= 0xf;
    return (a << 12) | (i << 8) | (i << 4) | i;
}

static void apply_depth_settings(void) {
    int z_cmp = (sOtherModeL & Z_CMP) != 0;
    int z_upd = (sOtherModeL & Z_UPD) != 0;

    if (z_cmp != sDepthTestEnabled) {
        flush_triangles();
        sDepthTestEnabled = z_cmp;
        sPvrColDirty = 1;
        sPvrTexDirty = 1;
    }

    if (z_upd != sDepthWriteEnabled) {
        flush_triangles();
        sDepthWriteEnabled = z_upd;
        sPvrColDirty = 1;
        sPvrTexDirty = 1;
    }
}

/* Textures with multi-bit alpha (IA, I, CI) need ARGB4444.
   RGBA textures only have 1-bit alpha → use ARGB1555 for full RGB precision. */
static inline int tex_needs_multi_alpha(u32 fmt) {
    return (fmt == G_IM_FMT_IA || fmt == G_IM_FMT_I || (fmt == G_IM_FMT_CI && sTlutType == 3));
}

static inline u32 pvr_tex_fmt_for(u32 fmt, u32 siz) {
    /* G_IM_FMT_YUV (unused by MM) marks the renderer's own opaque RGB565 textures
       (recolour bakes of fully opaque textures, see recolor_texture) */
    if (fmt == G_IM_FMT_YUV) return PVR_TXRFMT_RGB565;
    if (siz == G_IM_SIZ_32b) return PVR_TXRFMT_ARGB4444;
    return tex_needs_multi_alpha(fmt) ? PVR_TXRFMT_ARGB4444 : PVR_TXRFMT_ARGB1555;
}

/* ==== VisMono (flashback desaturation), source-side ==========================
   The N64 effect reads the finished framebuffer as a texture, converts each
   pixel to intensity and lerps env(black)->prim by it, blended by prim alpha.
   PVR can't read the cfb usefully, so the same transform is applied to every
   COLOR SOURCE instead (user's design, 2026-09-04): all texels at conversion
   time, all final vertex/texrect/fill colors at emit time, and the fog color.
   Any blend of grays is gray, so the frame is monochrome by construction; only
   relative brightness can differ slightly (luma of a product vs product of
   lumas). On toggle/change the texture cache (and the BG cache) is wiped so
   everything re-bakes -- naive per-frame rebake if the alpha ramps (sepia
   cutscene cmd); optimize later if it's too slow. */
static u32 sVisMonoWant = 0;   /* 0xAARRGGBB prim (A = blend alpha); 0 = off */
static u32 sVisMonoFrame = 0;  /* this frame's setting (the cache was flushed when it changed) */
static DC_HOT u32 sVisMonoCur = 0;    /* applied now: sVisMonoFrame until the 'VMOF' marker, then 0 */
/* Texture-cache version salt: a texture baked through the transform never matches a lookup
   made with it off (the text box after 'VMOF') or the other way round. */
#define VISMONO_TEX_SALT (sVisMonoCur ? 0x9E370001u : 0u)

void dc_vismono_set(u8 r, u8 g, u8 b, u8 a) {
    sVisMonoWant = a ? (((u32)a << 24) | ((u32)r << 16) | ((u32)g << 8) | b) : 0;
}

static inline u32 vismono_argb(u32 argb) {
    if (!sVisMonoCur)
        return argb;
    u32 a = sVisMonoCur >> 24;
    u32 pr = (sVisMonoCur >> 16) & 0xFF, pg = (sVisMonoCur >> 8) & 0xFF, pb = sVisMonoCur & 0xFF;
    u32 r = (argb >> 16) & 0xFF, g = (argb >> 8) & 0xFF, b = argb & 0xFF;
    u32 I = (2 * r + 4 * g + b + 3) / 7;
    u32 tr = (pr * I + 127) / 255, tg = (pg * I + 127) / 255, tb = (pb * I + 127) / 255;
    r = (tr * a + r * (255 - a) + 127) / 255;
    g = (tg * a + g * (255 - a) + 127) / 255;
    b = (tb * a + b * (255 - a) + 127) / 255;
    return (argb & 0xFF000000u) | (r << 16) | (g << 8) | b;
}

/* In-place transform of converted texels (only two formats exist in this
   pipeline; BG uses ARGB1555 too). Alpha bits untouched. */
static void vismono_bake_texels(u16* p, u32 n, u32 pvrfmt) {
    if (!sVisMonoCur)
        return;
    if (pvrfmt == PVR_TXRFMT_ARGB4444) {
        for (u32 i = 0; i < n; i++) {
            u16 v = p[i];
            u32 r = (v >> 8) & 0xF, g = (v >> 4) & 0xF, b = v & 0xF;
            u32 c = vismono_argb(0xFF000000u | (r * 17 << 16) | (g * 17 << 8) | (b * 17));
            p[i] = (v & 0xF000) | ((((c >> 16) & 0xFF) >> 4) << 8) |
                   ((((c >> 8) & 0xFF) >> 4) << 4) | ((c & 0xFF) >> 4);
        }
    } else if (pvrfmt == PVR_TXRFMT_RGB565) {
        for (u32 i = 0; i < n; i++) {
            u16 v = p[i];
            u32 r = (v >> 11) & 0x1F, g = (v >> 5) & 0x3F, b = v & 0x1F;
            u32 c = vismono_argb(0xFF000000u | (((r << 3) | (r >> 2)) << 16) |
                                 (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2)));
            p[i] = (u16)(((((c >> 16) & 0xFF) >> 3) << 11) | ((((c >> 8) & 0xFF) >> 2) << 5) | ((c & 0xFF) >> 3));
        }
    } else { /* ARGB1555 */
        for (u32 i = 0; i < n; i++) {
            u16 v = p[i];
            u32 r = (v >> 10) & 0x1F, g = (v >> 5) & 0x1F, b = v & 0x1F;
            u32 c = vismono_argb(0xFF000000u | (((r << 3) | (r >> 2)) << 16) |
                                 (((g << 3) | (g >> 2)) << 8) | ((b << 3) | (b >> 2)));
            p[i] = (v & 0x8000) | ((((c >> 16) & 0xFF) >> 3) << 10) |
                   ((((c >> 8) & 0xFF) >> 3) << 5) | ((c & 0xFF) >> 3);
        }
    }
}

static void swap_bytes_64(u8* data, size_t size) {
    for (size_t i = 0; i + 7 < size; i += 8) {
        u8 tmp;
        tmp = data[i + 0];
        data[i + 0] = data[i + 7];
        data[i + 7] = tmp;
        tmp = data[i + 1];
        data[i + 1] = data[i + 6];
        data[i + 6] = tmp;
        tmp = data[i + 2];
        data[i + 2] = data[i + 5];
        data[i + 5] = tmp;
        tmp = data[i + 3];
        data[i + 3] = data[i + 4];
        data[i + 4] = tmp;
    }
}

/* Gather a width x height block out of a strided source image, undoing the
   big-endian u64 word order as we go (see swap_bytes_64). LoadTile can point a
   tile at a sub-rectangle of a larger image, in which case the source rows are
   `stride_bytes` apart while the tile only wants `row_bytes` of each. Reading
   them contiguously instead shears the image diagonally -- that was the Deku
   Tree water. Only CI8 used to handle this (convert_ci8_strided); doing it here
   means every format gets it and the converters all see a contiguous block. */
static void unswizzle_strided_be64(u8* dst, const void* src,
                                   u32 row_bytes, u32 stride_bytes, u32 height) {
    const u8* base = (const u8*)src;
    u32 misalign = (u32)((uintptr_t)base & 7u);
    const u8* aligned = base - misalign;
    for (u32 t = 0; t < height; t++) {
        u32 row0 = misalign + t * stride_bytes;
        u8* out = dst + (size_t)t * row_bytes;
        for (u32 i = 0; i < row_bytes; i++) {
            u32 pos = row0 + i;
            out[i] = aligned[(pos & ~7u) | (7u - (pos & 7u))];
        }
    }
}

void* pc_resolve_addr(u32 addr) {
    if (addr == 0)
        return NULL;
    u32 seg = (addr >> 24) & 0xFF;
    if (seg <= 0x0F) {
        if (gSegments[seg] == 0)
            return NULL;
        return (void*)(gSegments[seg] + (addr & 0x00FFFFFF));
    }
    return (void*)(uintptr_t)addr;
}

// Get the UV scale for a texture
static void get_texture_uv_scale(TextureCacheEntry *entry, float* u_scale, float* v_scale) {
    if (entry) {
        *u_scale = entry->pow2Info.u_scale;
        *v_scale = entry->pow2Info.v_scale;
    } else {
        *u_scale = 1.0f;
        *v_scale = 1.0f;
    }
}

static void pad_texture_to_pow2(u16* data, int srcW, int srcH, int dstW, int dstH) {
    // Process rows from bottom to top for safe in-place expansion
    for (int y = srcH - 1; y >= 0; y--) {
        u16* srcRow = &data[y * srcW];
        u16* dstRow = &data[y * dstW];

        // Move the row data (memmove handles overlap)
        if (srcRow != dstRow) {
            memmove(dstRow, srcRow, srcW * sizeof(u16));
        }

        // Replicate rightmost pixel into padding (instead of black)
        if (dstW > srcW) {
            u16 edgePixel = dstRow[srcW - 1];
            for (int x = srcW; x < dstW; x++) {
                dstRow[x] = edgePixel;
            }
        }
    }

    // Replicate bottom row into padding rows (instead of black)
    if (dstH > srcH) {
        u16* lastValidRow = &data[(srcH - 1) * dstW];
        for (int y = srcH; y < dstH; y++) {
            memcpy(&data[y * dstW], lastValidRow, dstW * sizeof(u16));
        }
    }
}

static void convert_rgba32(u8 *swapped, u16* tex_data, u32 count) {
    u32 *swapped32 = (u32*)swapped;
    for (u32 i=0;i<count;i++) {
        u32 p = swapped32[i];
        uint8_t a = (p >> 28) & 0xf;
        uint8_t b = (p >> 20) & 0xf;
        uint8_t g = (p >> 12) & 0xf;
        uint8_t r = (p >> 4) & 0xf;
        tex_data[i] = (a << 12) | (r << 8) | (g << 4) | (b);
    }
}

static void convert_rgba16(u8* swapped, u16* tex_data, u32 count) {
    u16* src16 = (u16*)swapped;
    for (u32 i = 0; i < count; i++) {
        u16 val = __builtin_bswap16(src16[i]);
        tex_data[i] = (val << 15) | (val >> 1);
    }
}

static void convert_ia16(u8* swapped, u16* tex_data, u32 count) {
    u16* src16 = (u16*)swapped;
    for (u32 i = 0; i < count; i++) {
        u16 val = src16[i];
        uint8_t al = (val >> 12) & 0xF;
        uint8_t in = (val >> 4) & 0xF;
        tex_data[i] = (al << 12) | (in << 8) | (in << 4) | in;
    }
}

static void convert_ia8(u8* swapped, u16* tex_data, u32 count) {
    for (u32 i = 0; i < count; i++) {
        uint8_t val = swapped[i];
        uint8_t in = ((val >> 4) & 0xf);
        uint8_t al = (val & 0xf);
        tex_data[i] = (al << 12) | (in << 8) | (in << 4) | in;
    }
}

static void convert_ia4(u8* swapped, u16* tex_data, u32 count) {
    for (u32 i = 0; i < count; i++) {
        u8 byte = swapped[i / 2];
        u8 nibble = (i % 2) ? (byte & 0xF) : (byte >> 4);
        /* IA4 = 3-bit intensity + 1-bit alpha. Expand the 3-bit intensity to the
           full 4-bit ARGB4444 range by bit-replication (7 -> 15), otherwise a
           white texel lands at 7/15 (~47%) and renders dark gray. */
        u8 i3 = (nibble >> 1) & 0x7;
        u8 intensity = (i3 << 1) | (i3 >> 2);
        u8 alpha = nibble & 1;
        alpha = alpha ? 15 : 0;
        tex_data[i] = (alpha << 12) | (intensity << 8) | (intensity << 4) | intensity;
    }
}

static void convert_i8(u8* swapped, u16* tex_data, u32 count) {
    for (u32 i = 0; i < count; i++) {
        u8 val = (swapped[i] >> 4) & 0xF;
        tex_data[i] = (val << 12) | (val << 8) | (val << 4) | val;
    }
}

static void convert_i4(u8* swapped, u16* tex_data, u32 count) {
    SHZ_PREFETCH(swapped);
    for (u32 i = 0; i < count; i++) {
        u8 byte = swapped[i / 2];
        u8 val = (i % 2) ? (byte & 0xF) : ((byte >> 4) & 0xF);
        tex_data[i] = (val << 12) | (val << 8) | (val << 4) | val;
    }
}

static void convert_ci8_nostride(u8* swapped, u16* tex_data, u32 count) {
    SHZ_PREFETCH(swapped);
    for (u32 i = 0; i < count; i++) {
        tex_data[i] = sTLUT[swapped[i]];
    }
}


static void convert_ci4(u8* swapped, u16* tex_data, int palette, u32 count) {
    for (u32 i = 0; i < count; i++) {
        u8 byte = swapped[i / 2];
        u8 nibble = (i % 2) ? (byte & 0xF) : (byte >> 4);
        tex_data[i] = sTLUT[(palette << 4) | nibble];
    }
}

/*
 * Content-keyed cache for small textures. MM streams font glyphs (and item/button icons)
 * into a few RAM buffers, so the address-keyed cache re-uploaded every glyph each time a
 * text box opened (85+ uploads in one frame, a 70 ms frame). Small non-palette textures
 * are also looked up by a hash of their bytes; a match reuses the VRAM copy. These
 * textures are owned by this table (entries pointing at them have shared = pad[0] = 1)
 * and are freed only when the texture cache is flushed.
 */
#define GLYPH_SLOTS 512
#define GLYPH_MAX_BYTES 512
typedef struct {
    u32 hash;
    u32 dims; /* fmt << 28 | siz << 24 | width << 12 | height */
    TexHandle id;
} GlyphTex;
static GlyphTex sGlyphTex[GLYPH_SLOTS];
static u32 sGlyphCount;

static u32 glyph_hash(const u8* p, u32 n) {
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h ? h : 1;
}

static GlyphTex* glyph_find(u32 hash, u32 dims, int insert) {
    u32 i = hash & (GLYPH_SLOTS - 1);
    for (u32 k = 0; k < GLYPH_SLOTS; k++, i = (i + 1) & (GLYPH_SLOTS - 1)) {
        if (sGlyphTex[i].hash == 0) {
            if (!insert || sGlyphCount >= GLYPH_SLOTS * 3 / 4) {
                return NULL;
            }
            sGlyphTex[i].hash = hash;
            sGlyphTex[i].dims = dims;
            sGlyphTex[i].id = 0;
            sGlyphCount++;
            return &sGlyphTex[i];
        }
        if (sGlyphTex[i].hash == hash && sGlyphTex[i].dims == dims) {
            return &sGlyphTex[i];
        }
    }
    return NULL;
}

static void glyph_cache_flush(void) {
    for (u32 i = 0; i < GLYPH_SLOTS; i++) {
        if (sGlyphTex[i].hash != 0 && sGlyphTex[i].id) {
            pvr_mem_free(sGlyphTex[i].id);
        }
    }
    memset(sGlyphTex, 0, sizeof(sGlyphTex));
    sGlyphCount = 0;
}

/* N64 texels (byte-swapped) -> 16-bit PVR texels in pvr_tex_fmt_for(fmt, siz). */
static void convert_texels(u8* swapped, u16* tex_data, u32 fmt, u32 siz, u32 palette, u32 count) {
    switch (fmt) {
        case G_IM_FMT_RGBA: {
            switch (siz) {
                case G_IM_SIZ_16b:
                    convert_rgba16(swapped, tex_data, count);
                    break;
                case G_IM_SIZ_32b:
                    convert_rgba32(swapped, tex_data, count);
                    break;
                default:
                    break;
            }
        }
        break;

        case G_IM_FMT_IA: {
            switch (siz) {
                case G_IM_SIZ_16b:
                    convert_ia16(swapped, tex_data, count);
                    break;
                case G_IM_SIZ_8b:
                    convert_ia8(swapped, tex_data, count);
                    break;
                case G_IM_SIZ_4b:
                    convert_ia4(swapped, tex_data, count);
                    break;
                default:
                    break;
            
            }
        }
        break;

        case G_IM_FMT_I: {
            switch (siz) {
                case G_IM_SIZ_8b:
                    convert_i8(swapped, tex_data, count);
                    break;
                case G_IM_SIZ_4b:
                    convert_i4(swapped, tex_data, count);
                    break;
                default:
                    break;
            }
        }
        break;

        case G_IM_FMT_CI: {
            switch (siz) {
                case G_IM_SIZ_8b:
                    convert_ci8_nostride(swapped, tex_data, count);
                    break;
                case G_IM_SIZ_4b:
                    convert_ci4(swapped, tex_data, palette, count);
                    break;
                default:
                    break;
            }
        }
        break;
    }

}

/* Bake B + (A - B) * texel into converted 16-bit texels, per channel; alpha kept. */
u32 gDcRecolorBakes;
static void recolor_texels(u16* t, u32 n, u32 pvrFmt) {
    float A[3], D[3];

    gDcRecolorBakes++;
#ifdef DC_REC_TRACE
    if (sDbgFrameNo >= 700 && sDbgFrameNo < 720)
        printf("RECTRACE texels f%u n %u tex %08X A %.3f %.3f %.3f B %.3f %.3f %.3f\n", (unsigned)sDbgFrameNo, (unsigned)n,
               (unsigned)sTiles[0].texAddr, (double)sRecolorA[0], (double)sRecolorA[1], (double)sRecolorA[2],
               (double)sRecolorB[0], (double)sRecolorB[1], (double)sRecolorB[2]);
#endif
#ifdef DC_CC_TRACE
    if (gDcRecolorBakes < 300)
        printf("RECOLOR f%u mode %d n %u A %.2f %.2f %.2f B %.2f %.2f %.2f tex %08X comb %08X%08X\n", (unsigned)sDbgFrameNo,
               sRecolorMode, (unsigned)n, (double)sRecolorA[0], (double)sRecolorA[1], (double)sRecolorA[2],
               (double)sRecolorB[0], (double)sRecolorB[1], (double)sRecolorB[2], (unsigned)sTiles[0].texAddr,
               (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode);
#endif

    for (int i = 0; i < 3; i++) {
        A[i] = sRecolorB[i];
        D[i] = sRecolorA[i] - sRecolorB[i];
    }
    if (pvrFmt == PVR_TXRFMT_ARGB4444) {
        for (u32 k = 0; k < n; k++) {
            u16 v = t[k];
            u32 r = (u32)((A[0] + D[0] * (float)((v >> 8) & 15) * (1.0f / 15.0f)) * 15.0f + 0.5f);
            u32 g = (u32)((A[1] + D[1] * (float)((v >> 4) & 15) * (1.0f / 15.0f)) * 15.0f + 0.5f);
            u32 b = (u32)((A[2] + D[2] * (float)(v & 15) * (1.0f / 15.0f)) * 15.0f + 0.5f);
            t[k] = (u16)((v & 0xF000) | ((r > 15 ? 15 : r) << 8) | ((g > 15 ? 15 : g) << 4) | (b > 15 ? 15 : b));
        }
    } else if (pvrFmt == PVR_TXRFMT_ARGB1555) {
        for (u32 k = 0; k < n; k++) {
            u16 v = t[k];
            u32 r = (u32)((A[0] + D[0] * (float)((v >> 10) & 31) * (1.0f / 31.0f)) * 31.0f + 0.5f);
            u32 g = (u32)((A[1] + D[1] * (float)((v >> 5) & 31) * (1.0f / 31.0f)) * 31.0f + 0.5f);
            u32 b = (u32)((A[2] + D[2] * (float)(v & 31) * (1.0f / 31.0f)) * 31.0f + 0.5f);
            t[k] = (u16)((v & 0x8000) | ((r > 31 ? 31 : r) << 10) | ((g > 31 ? 31 : g) << 5) | (b > 31 ? 31 : b));
        }
    } else { /* RGB565 */
        for (u32 k = 0; k < n; k++) {
            u16 v = t[k];
            u32 r = (u32)((A[0] + D[0] * (float)((v >> 11) & 31) * (1.0f / 31.0f)) * 31.0f + 0.5f);
            u32 g = (u32)((A[1] + D[1] * (float)((v >> 5) & 63) * (1.0f / 63.0f)) * 63.0f + 0.5f);
            u32 b = (u32)((A[2] + D[2] * (float)(v & 31) * (1.0f / 31.0f)) * 31.0f + 0.5f);
            t[k] = (u16)(((r > 31 ? 31 : r) << 11) | ((g > 63 ? 63 : g) << 5) | (b > 31 ? 31 : b));
        }
    }
}

/* ==== Two-texture products ===================================================
   Operand classes of the cycle-0 combiner, for the product bake. */
/* PO_P / PO_E: primitive / environment colour. They count as PO_N (a factor the vertex
   colour supplies) except in a constant bake (sProdConst), where their real values enter
   the formula per channel. */
enum { PO_ZERO, PO_ONE, PO_T0, PO_T1, PO_T0A, PO_T1A, PO_PLOD, PO_N, PO_P, PO_E, PO_BAD };
static u8 sProdOps[8]; /* colour a b c d, alpha a b c d */
static u8 sProdConst; /* 0, or PO_P / PO_E: the colour formula's constant, baked at its value */
static int po_isn(int o) { return o == PO_N || o == PO_P || o == PO_E; }
static float sProdDenC, sProdDenA;

static int po_tex(int o) { return o >= PO_T0 && o <= PO_T1A; }
static int po_tile(int o) { return (o == PO_T1 || o == PO_T1A); }

static int po_col_ab(int m, int isB) {
    if (m == 1) return PO_T0;
    if (m == 2) return PO_T1;
    if (m == 3) return PO_P;
    if (m == 5) return PO_E;
    if (m == 4) return PO_N;
    if (m == 6) return isB ? PO_BAD : PO_ONE;
    if (m >= 8) return PO_ZERO;
    return PO_BAD;
}
static int po_col_c(int m) {
    switch (m) {
        case 1: return PO_T0;
        case 2: return PO_T1;
        case 3: return PO_P;
        case 5: return PO_E;
        case 4: case 10: case 11: case 12: return PO_N;
        case 8: return PO_T0A;
        case 9: return PO_T1A;
        case 14: return PO_PLOD;
        default: return m >= 16 ? PO_ZERO : PO_BAD;
    }
}
static int po_col_d(int m) {
    if (m == 1) return PO_T0;
    if (m == 2) return PO_T1;
    if (m == 3) return PO_P;
    if (m == 5) return PO_E;
    if (m == 4) return PO_N;
    if (m == 6) return PO_ONE;
    if (m == 7) return PO_ZERO;
    return PO_BAD;
}
static int po_al_abd(int m) {
    if (m == 1) return PO_T0A;
    if (m == 2) return PO_T1A;
    if (m >= 3 && m <= 5) return PO_N;
    if (m == 6) return PO_ONE;
    if (m == 7) return PO_ZERO;
    return PO_BAD;
}
static int po_al_c(int m) {
    if (m == 1) return PO_T0A;
    if (m == 2) return PO_T1A;
    if (m >= 3 && m <= 5) return PO_N;
    if (m == 6) return PO_PLOD;
    if (m == 7) return PO_ZERO;
    return PO_BAD;
}

/* The bake stores F(texels) / F(1): the per-vertex colour already supplies F with
   both texels = 1 (sTexSubst), and their product is F only when the non-texture
   inputs enter as a factor. Additive non-texture terms with texels -> refuse. */
static int po_formula_ok(const u8* o) {
    int hasT = 0, hasN = 0;

    for (int i = 0; i < 4; i++) {
        if (o[i] == PO_BAD) return 0;
        hasT |= po_tex(o[i]);
        hasN |= po_isn(o[i]);
    }
    if (!hasT || !hasN) return 1;
    if (o[1] != PO_ZERO || o[3] != PO_ZERO) return 0;
    return po_isn(o[0]) != po_isn(o[2]);
}
/* A constant added to texels, (TEXEL1 - PRIMITIVE) * PRIM_LOD_FRAC + TEXEL0 (the ice of
   gEffIceFragment3DL, freeze effects, song wipes): no vertex factor can carry it and the
   PVR cannot subtract, so the two-pass path drew the ice bright and milky. Bakeable with
   the constant's real value when the formula reads both tiles, no shade, and one constant
   colour; returns that constant (PO_P / PO_E) or 0. */
static int po_formula_const(const u8* o) {
    int k = 0, t0 = 0, t1 = 0;

    for (int i = 0; i < 4; i++) {
        if (o[i] == PO_BAD || o[i] == PO_N) return 0;
        if (o[i] == PO_P || o[i] == PO_E) {
            if (k && k != o[i]) return 0;
            k = o[i];
        }
        t0 |= (o[i] == PO_T0 || o[i] == PO_T0A);
        t1 |= (o[i] == PO_T1 || o[i] == PO_T1A);
    }
    return (t0 && t1) ? k : 0;
}
/* One texture multiplies the other: the case the two-pass path gets wrong. */
static int po_cross(const u8* o) {
    if (!po_tex(o[2])) return 0;
    return (po_tex(o[0]) && po_tile(o[0]) != po_tile(o[2])) || (po_tex(o[1]) && po_tile(o[1]) != po_tile(o[2]));
}
static float po_val(int o, int alpha, int ch, const float* t0, const float* t1) {
    switch (o) {
        case PO_ONE: case PO_N: return 1.0f;
        case PO_P: return sProdConst ? (alpha ? sPrimColor[3] : sPrimColor[ch]) : 1.0f;
        case PO_E: return sProdConst ? (alpha ? sEnvColor[3] : sEnvColor[ch]) : 1.0f;
        case PO_T0: return alpha ? t0[3] : t0[ch];
        case PO_T1: return alpha ? t1[3] : t1[ch];
        case PO_T0A: return t0[3];
        case PO_T1A: return t1[3];
        case PO_PLOD: return sPrimLodFrac;
        default: return 0.0f;
    }
}
static float po_eval(const u8* o, int alpha, int ch, const float* t0, const float* t1) {
    return (po_val(o[0], alpha, ch, t0, t1) - po_val(o[1], alpha, ch, t0, t1)) * po_val(o[2], alpha, ch, t0, t1) +
           po_val(o[3], alpha, ch, t0, t1);
}

static void prod_tiles_changed(void) {
    flush_triangles();
    sTiles[G_TX_RENDERTILE].texDirty = 1;
    sPvrTexDirty = 1;
}

static void product_update(void) {
    const __typeof__(sCombinerState)* c = &sCombinerState;
    int want = 0;

    sProdOps[0] = po_col_ab(c->a0, 0);
    sProdOps[1] = po_col_ab(c->b0, 1);
    sProdOps[2] = po_col_c(c->c0);
    sProdOps[3] = po_col_d(c->d0);
    sProdOps[4] = po_al_abd(c->aa0);
    sProdOps[5] = po_al_abd(c->ab0);
    sProdOps[6] = po_al_c(c->ac0);
    sProdOps[7] = po_al_abd(c->ad0);
    sProdConst = 0;
    if (!po_formula_ok(sProdOps) && po_formula_ok(sProdOps + 4)) sProdConst = (u8)po_formula_const(sProdOps);
    if (po_formula_ok(sProdOps + 4) &&
        (sProdConst || (po_formula_ok(sProdOps) && (po_cross(sProdOps) || po_cross(sProdOps + 4))))) {
        int same = c->a1 == c->a0 && c->b1 == c->b0 && c->c1 == c->c0 && c->d1 == c->d0 && c->aa1 == c->aa0 &&
                   c->ab1 == c->ab0 && c->ac1 == c->ac0 && c->ad1 == c->ad0;
        int tex1 = c->a1 == 1 || c->a1 == 2 || c->b1 == 1 || c->b1 == 2 || c->c1 == 1 || c->c1 == 2 || c->c1 == 8 ||
                   c->c1 == 9 || c->d1 == 1 || c->d1 == 2 || c->aa1 == 1 || c->aa1 == 2 || c->ab1 == 1 ||
                   c->ab1 == 2 || c->ac1 == 1 || c->ac1 == 2 || c->ad1 == 1 || c->ad1 == 2;
        want = same || !tex1;
    }
    if (want || sProdWanted) {
        prod_tiles_changed();
        if (!want) sProdActive = 0;
    }
    sProdWanted = want;
}

/* ---- product bake ----
   One texture holding cycle 0 of the combiner evaluated per texel, laid out in
   tile-0 texel space. Tile 1 is sampled where the RDP would: same S/T, its own
   shift and origin. Along a wrapping axis the bake spans the longer of the two
   periods (tile 0 mirrored explicitly, so the PVR flip is turned off there);
   along a clamped axis it is tile 0's extent and the PVR clamps as before. */
#define PROD_SLOTS 32
#define PROD_MAX_TEXELS 8192
/* A bake bigger than PROD_MAX_TEXELS (up to 256 x 256) when that is what it takes to hold
   a whole period of the slower texture: Clock Town's walls multiply a 64x64 detail map at
   4x by a 32x32 moss map at 1/2x, a 256 x 256 bake. Cut down to tile 0's 64 x 64, the moss
   map showed 8 of its 32 texels, tiled every 64 detail texels: blocky green squares instead
   of the moss arcs. At most PROD_LARGE_SLOTS such bakes in use (128 KB of VRAM each;
   South Clock Town has 8 moss maps over the same detail map);
   past that the old reduced size is used. */
#define PROD_MAX_TEXELS_LARGE (256 * 256)
#define PROD_LARGE_SLOTS 16
typedef struct {
    TextureCacheEntry e;
    u32 key, lastFrame, bytes, a0, a1;
    u32 fam, bakeFrame; /* key without the tile origins; frame of the bake */
    u32 provisional;    /* baked reduced because a large bake had already run that frame */
} ProdSlot;
static ProdSlot sProd[PROD_SLOTS];
#define REC_SLOTS 48 /* recoloured textures (recolor_texture) */
static ProdSlot sRec[REC_SLOTS];
static u8 __attribute__((aligned(32))) sProdRaw[16384];
static u16 __attribute__((aligned(32))) sProdTex[4096];
static u8 __attribute__((aligned(32))) sProdT0[4096 * 4], sProdT1[4096 * 4];
/* What sProdT0/sProdT1 hold (prod_decode_cached): a scrolling texture re-bakes with
   the same sources, so they are decoded once. 0 = nothing valid. */
static u32 sProdDecKey[2], sProdDecAddr[2];
static u16 sProdIdx[4][256];
/* Tile 1 magnified against the bake grid (each of its texels spans several bake texels)
   with bilinear filtering on: it is resampled bilinearly into a row buffer per bake row
   (second neighbours and 0..256 weights per column / row below), as the RDP filters it.
   Nearest sampling turned Clock Town's moss map (1 texel per 8 bake texels) into blocks. */
static u8 sProdBil;
static u16 sProdIdxB[2][256];   /* [0] second column, [1] second row of tile 1 */
static u16 sProdFrac[2][256];   /* weight of the second neighbour, 0..256 */
static u16 sProdIdent[256];
static u32 __attribute__((aligned(32))) sProdT1Row[256];
u32 gDcProdBakes;
uint64_t gDcProdBakeNs;
/* Opaque products drawn in passes instead of baked. A product whose tiles scroll against
   each other gets a new bake key every frame and was re-baked every third frame (Southern
   Swamp's water by the potion shop, ~14 ms per 128 x 128 bake; Pinnacle Rock's sea, ~30
   bakes a second, 14-17 fps). When the colour is the plain product TEX0 * TEX1 (times a
   non-texture input) and the draw is opaque, the PVR does it exactly, as the RDP does,
   each tile filtered on its own:
     base pass: tile 0 x vertex colour, unfogged (punch-through when alpha-tested);
     pass 2:    framebuffer x tile 1 (TR list, DESTCOLOR; EQUAL depth when tile 0's alpha
                cuts holes, so only the pixels the base pass kept);
     pass 3:    when fogged, the fog colour over it at the vertex fog amount.
   sProdMulPass marks the draw. -DDC_PROD_MULPASS=0 bakes them as before. */
#ifndef DC_PROD_MULPASS
#define DC_PROD_MULPASS 1
#endif
static u8 sProdMulPass;

static void prod_flush(void) {
    for (int i = 0; i < PROD_SLOTS; i++) {
        if (sProd[i].e.id) pvr_mem_free(sProd[i].e.id);
    }
    memset(sProd, 0, sizeof(sProd));
    for (int i = 0; i < REC_SLOTS; i++) {
        if (sRec[i].e.id) pvr_mem_free(sRec[i].e.id);
    }
    memset(sRec, 0, sizeof(ProdSlot) * REC_SLOTS);
    sProdDecKey[0] = sProdDecKey[1] = 0;
    sProdActive = 0;
    sRecolorActive = 0;
}

static void prod_invalidate(u32 lo, u32 hi) {
    for (int t = 0; t < 2; t++) {
        if (sProdDecAddr[t] >= lo && sProdDecAddr[t] < hi) sProdDecKey[t] = 0;
    }
    for (int i = 0; i < PROD_SLOTS; i++) {
        if ((sProd[i].a0 >= lo && sProd[i].a0 < hi) || (sProd[i].a1 >= lo && sProd[i].a1 < hi)) sProd[i].key = 0;
    }
    for (int i = 0; i < REC_SLOTS; i++) {
        if (sRec[i].a0 >= lo && sRec[i].a0 < hi) sRec[i].key = 0;
    }
}

/* VRAM for a bake slot. When it is full, free the bakes not drawn in the last two frames
   (both pools; the PVR is done with them) and try again. The opening intro filled VRAM
   with the Clock Town moss walls' large bakes, which stay for up to 1200 idle frames, and
   from the moon shots to the title screen every new bake failed silently, a surface drawn
   without its bake for that frame (each intro loop, ~170 s apart in Flycast). */
static u32 sBakeOomLogged;
/* Free every bake not drawn in the last two frames (both pools) except `keep`; bytes freed. */
static u32 bake_reclaim_idle(const ProdSlot* keep) {
    u32 freed = 0;

    for (int pool = 0; pool < 2; pool++) {
        ProdSlot* s = pool ? sRec : sProd;
        const int n = pool ? REC_SLOTS : PROD_SLOTS;

        for (int i = 0; i < n; i++) {
            ProdSlot* q = &s[i];

            if (q == keep || q->e.id == NULL || q->lastFrame + 2u >= sDbgFrameNo) continue;
            pvr_mem_free(q->e.id);
            freed += q->bytes;
            q->e.id = NULL;
            q->bytes = 0;
            q->key = 0;
        }
    }
    return freed;
}
static pvr_ptr_t bake_vram_alloc(const ProdSlot* keep, u32 bytes) {
    pvr_ptr_t p = pvr_mem_malloc(bytes);
    u32 freed;

    if (p) return p;
    freed = bake_reclaim_idle(keep);
    p = pvr_mem_malloc(bytes);
    if (sBakeOomLogged < 32) {
        sBakeOomLogged++;
        printf("PVROOM: bake %u B: freed %u B of idle bakes, %s (vram free %u)\n", (unsigned)bytes, (unsigned)freed,
               p ? "retry ok" : "still failed", (unsigned)pvr_mem_available());
    }
    return p;
}

static u32 prod_tile_addr(int t) {
    return (u32)(uintptr_t)pc_resolve_addr(sTiles[t].texAddr ? sTiles[t].texAddr : sCurTexAddr);
}

static u32 prod_key_now(u32* famOut) {
    u32 w[20], h = 2166136261u, hf = 2166136261u;
    int n = 0;
    union { float f; u32 u; } plod;

    if ((sTiles[0].fmt == G_IM_FMT_CI || sTiles[1].fmt == G_IM_FMT_CI) && sTlutDirty) {
        sTlutChecksum = compute_tlut_checksum();
        sTlutDirty = 0;
    }
    for (int t = 0; t < 2; t++) {
        const TileDescriptor* d = &sTiles[t];

        w[n++] = prod_tile_addr(t);
        w[n++] = d->fmt | (d->siz << 4) | (d->palette << 8) | (d->texCms << 12) | (d->texCmt << 14) |
                 (d->shifts << 16) | (d->shiftt << 20) | (d->cms << 24) | (d->cmt << 26);
        w[n++] = (u32)d->width | ((u32)d->height << 16);
        w[n++] = d->uls | (d->ult << 16);
        w[n++] = d->src_stride;
    }
    plod.f = sPrimLodFrac;
    w[n++] = (u32)(sCombineMode >> 32);
    w[n++] = (u32)sCombineMode;
    w[n++] = plod.u;
    w[n++] = (sTiles[0].fmt == G_IM_FMT_CI || sTiles[1].fmt == G_IM_FMT_CI) ? sTlutChecksum : 0;
    w[n++] = sVisMonoCur;
    if (sProdConst) {
        const float* kc = sProdConst == PO_P ? sPrimColor : sEnvColor;

        w[n++] = ((u32)(kc[0] * 255.0f) << 24) | ((u32)(kc[1] * 255.0f) << 16) | ((u32)(kc[2] * 255.0f) << 8) |
                 (u32)(kc[3] * 255.0f);
    }
    for (int i = 0; i < n; i++) {
        h = (h ^ w[i]) * 16777619u;
        /* the family skips uls|ult of both tiles and the per-frame colour inputs (prim LOD
           fraction, prim/env constant): the title card's six flame cells cycle their colours
           every frame and re-baked all six each frame (issue #1); -DDC_PROD_FAM_COLOR: as before */
#ifdef DC_PROD_FAM_COLOR
        if (i != 3 && i != 8) hf = (hf ^ w[i]) * 16777619u;
#else
        if (i != 3 && i != 8 && i != 12 && i != 15) hf = (hf ^ w[i]) * 16777619u;
#endif
    }
    *famOut = hf | 1;
    return h | 1;
}

static int prod_decode_cached(int t);
static int cc_zero_c(int m);
/* Alpha-tested (CVG_X_ALPHA) products whose alpha can't drop below 1 cut nothing, so the
   two-pass product stays exact: Pinnacle Rock's sea (an IA4 map with solid alpha times a
   scrolling RGBA16 map) re-baked ~34 times a second there, 17 fps. Cycle 0's alpha may read
   only the textures (at their smallest alpha); cycle 1 passes it on, or times a PRIM alpha
   of 1. */
static int prod_alpha_solid(void) {
    static u32 sKey[2];
    static u8 sMin[2];
    const __typeof__(sCombinerState)* c = &sCombinerState;
    float t0[4] = { 1, 1, 1, 1 }, t1[4] = { 1, 1, 1, 1 };

    for (int i = 4; i < 8; i++)
        if (po_isn(sProdOps[i]) || sProdOps[i] == PO_BAD) return 0;
    if (!((c->aa1 == 7 && c->ab1 == 7 && c->ac1 == 7 && c->ad1 == 0) ||
          (c->aa1 == 0 && c->ab1 == 7 && c->ad1 == 7 && c->ac1 == 3 && sPrimColor[3] >= 0.99f)))
        return 0;
    for (int t = 0; t < 2; t++) {
        if (!prod_decode_cached(t)) return 0;
        if (sKey[t] != sProdDecKey[t]) {
            const u8* px = t ? sProdT1 : sProdT0;
            u32 n = (u32)sTiles[t].width * (u32)sTiles[t].height;
            u8 m = 255;

            for (u32 k = 0; k < n; k++)
                if (px[k * 4 + 3] < m) m = px[k * 4 + 3];
            sMin[t] = m;
            sKey[t] = sProdDecKey[t];
        }
    }
    t0[3] = sMin[0] * (1.0f / 255.0f);
    t1[3] = sMin[1] * (1.0f / 255.0f);
    if (po_eval(sProdOps + 4, 1, 3, t0, t1) >= 0.99f) return 1;
    {
        /* Holes, but cut by tile 0's alpha alone (the sea's 1-bit IA4 map): the base pass
           (tile 0, punch-through) cuts the same holes and writes depth only where it keeps a
           pixel, so pass 2 can multiply with an EQUAL depth test. */
        float a[4] = { 1, 1, 1, 0 }, b[4] = { 1, 1, 1, 1 };

        if (po_eval(sProdOps + 4, 1, 3, a, b) < 0.01f) {
            a[3] = 1.0f;
            b[3] = 0.0f;
            if (po_eval(sProdOps + 4, 1, 3, a, b) >= 0.99f) {
                sProdMulEq = 1;
                return 1;
            }
        }
    }
    return 0;
}

static int prod_mul_ok(void) {
    const __typeof__(sCombinerState)* c = &sCombinerState;

    if (!DC_PROD_MULPASS || sBlendingEnabled || sTrBuffering || sPvrCurrentList != PVR_LIST_OP_POLY)
        return 0;
    /* colour cycle 0 = TEX0 * TEX1 (either order), nothing subtracted or added */
    if (!((c->a0 == 1 && c->c0 == 2) || (c->a0 == 2 && c->c0 == 1)) || c->b0 < 8 || c->d0 != 7) return 0;
    /* cycle 1: COMBINED times a non-texture input, or COMBINED passed on (nothing added,
       which the multiply would scale too) */
    if (!((c->a1 == 0 && c->b1 >= 8 && c->d1 == 7 && c->c1 >= 3 && c->c1 != 7 && c->c1 != 8 && c->c1 != 9) ||
          (c->d1 == 0 && cc_zero_c(c->c1))))
        return 0;
    if (sAlphaTestEnabled || sPtBuffering) return prod_alpha_solid();
    return 1;
}

/* Decode a tile to 8-bit RGBA. */
static int prod_decode(int t, u8* out) {
    const TileDescriptor* d = &sTiles[t];
    void* src = pc_resolve_addr(d->texAddr ? d->texAddr : sCurTexAddr);
    u32 w = (u32)d->width, h = (u32)d->height, count = w * h, bits, row, pf;

    if (!src || w == 0 || h == 0 || count > 4096) return 0;
    bits = (d->siz == G_IM_SIZ_4b) ? 4u : (d->siz == G_IM_SIZ_8b) ? 8u : (d->siz == G_IM_SIZ_16b) ? 16u : 32u;
    row = (w * bits + 7u) / 8u;
    if (d->src_stride != 0 && d->src_stride != w) {
        unswizzle_strided_be64(sProdRaw, src, row, (d->src_stride * bits + 7u) / 8u, h);
    } else {
        u32 bytes = row * h;

        memcpy(sProdRaw, src, bytes);
        swap_bytes_64(sProdRaw, bytes);
    }
    convert_texels(sProdRaw, sProdTex, d->fmt, d->siz, d->palette, count);
    pf = pvr_tex_fmt_for(d->fmt, d->siz);
    /* one 32-bit store per texel (bytes R, G, B, A in memory order), the format test outside the loop */
    u32* o32 = (u32*)out;
    if (pf == PVR_TXRFMT_ARGB4444) {
        for (u32 k = 0; k < count; k++) {
            const u32 v = sProdTex[k];
            o32[k] = (((v >> 8) & 15) * 17) | ((((v >> 4) & 15) * 17) << 8) | (((v & 15) * 17) << 16) | (((v >> 12) * 17) << 24);
        }
    } else {
        for (u32 k = 0; k < count; k++) {
            const u32 v = sProdTex[k];
            const u32 r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
            o32[k] = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) |
                     ((v & 0x8000) ? 0xFF000000u : 0u);
        }
    }
    return 1;
}

/* prod_decode into sProdT0 (t = 0) or sProdT1 (t = 1), skipped when that buffer already
   holds this tile's source. */
#ifdef DC_PERF
u32 gDcProdDecodes, gDcProdDecodeCI;
#endif
static int prod_decode_cached(int t) {
    const TileDescriptor* d = &sTiles[t];
    u32 a = prod_tile_addr(t), k = 2166136261u;
    u32 w[5] = { a, d->fmt | (d->siz << 4) | (d->palette << 8), (u32)d->width | ((u32)d->height << 16), d->src_stride,
                 (d->fmt == G_IM_FMT_CI) ? sTlutChecksum : 0 };

    for (int i = 0; i < 5; i++) k = (k ^ w[i]) * 16777619u;
    k |= 1;
    if (sProdDecKey[t] == k) return 1;
#ifdef DC_PERF
    {
        extern u32 gDcProdDecodes, gDcProdDecodeCI;
        gDcProdDecodes++;
        if (d->fmt == G_IM_FMT_CI) gDcProdDecodeCI++;
    }
#endif
#ifdef DC_REC_TRACE
    if (sDbgFrameNo >= 400 && sDbgFrameNo < 412)
        printf("DECTRACE f%u t%d addr %08X fmt %u siz %u %dx%d stride %u pal %u key %08X old %08X\n", (unsigned)sDbgFrameNo, t,
               (unsigned)a, (unsigned)d->fmt, (unsigned)d->siz, d->width, d->height, (unsigned)d->src_stride,
               (unsigned)d->palette, (unsigned)k, (unsigned)sProdDecKey[t]);
#endif
    sProdDecKey[t] = 0;
    if (sProdDecKey[t ^ 1] == k) {
        /* the same texture as the other tile (a texture times itself, scrolled two ways) */
        memcpy(t ? sProdT1 : sProdT0, t ? sProdT0 : sProdT1, (size_t)d->width * d->height * 4);
        sProdDecKey[t] = k;
        sProdDecAddr[t] = a;
        return 1;
    }
    if (!prod_decode(t, t ? sProdT1 : sProdT0)) return 0;
    sProdDecKey[t] = k;
    sProdDecAddr[t] = a;
    return 1;
}

static float prod_shift(u32 sh) {
    if (sh == 0) return 1.0f;
    if (sh <= 10) return 1.0f / (float)(1 << sh);
    return (float)(1 << (16 - sh));
}

/* Texel index along one axis of a tile after its wrap / mirror / clamp. */
static int prod_wrap(int x, int size, u32 cm) {
    if (cm & 2) return x < 0 ? 0 : (x >= size ? size - 1 : x);
    /* sizes are almost always powers of two: a mask is the same wrap without the
       division routine (its table misses the data cache on the console) */
    const int pow2 = size > 0 && (size & (size - 1)) == 0;
    if (cm & 1) {
        int p = size * 2, k = pow2 ? (x & (p - 1)) : x % p;

        if (k < 0) k += p;
        return k >= size ? p - 1 - k : k;
    }
    if (pow2) return x & (size - 1);
    x %= size;
    return x < 0 ? x + size : x;
}

/* Bake size along one axis; *flip set when tile 0's mirror is baked in. */
static int prod_axis(int w0, u32 cm0, u32 sh0, int w1, u32 cm1, u32 sh1, int* mirrored) {
    int len = w0;

    *mirrored = 0;
    if (cm0 & 2) return w0;
    if (cm0 & 1) { len = w0 * 2; *mirrored = 1; }
    /* Cover a whole period of tile 1, or for a clamped tile 1 its whole extent: Clock
       Town's moss maps are clamped and stretched once across a wall (32 texels at 1/2x over
       a 64-texel detail map at 4x = 256 bake texels). Cut at tile 0's 64, the bake repeated
       the first quarter of the moss every 64 texels. Past the extent the bake repeats where
       the RDP would clamp; the walls stay inside it. */
    {
        float p1 = (float)(w1 * ((cm1 & 1) && !(cm1 & 2) ? 2 : 1)) * prod_shift(sh0) / prod_shift(sh1);
        int ip = (int)(p1 + 0.5f);

        if (ip > len && ip <= 256) len = ip;
    }
    return len;
}

/* Bake parameters: per operand (a, b, c, d) the source-vector index of colour (cb, plus
   the channel when cs) and alpha (ab); rescale factors (16.16) for a folded-out constant. */
typedef struct {
    u8 cb[4], cs[4], ab[4];
    int icc[3], ia, W, H, w0, w1;
    u8 plod;
    u32 k; /* constant colour (sProdConst), RGBA bytes at source index 12..15 */
} ProdBake;

enum { PK_COPY, PK_MUL, PK_LERP, PK_GEN };

static int prod_kind(const u8* o, int scale) {
    if (scale != 65536) return PK_GEN;
    if (o[0] == 0 && o[1] == 0) return PK_COPY;
    if (o[1] == 0 && o[3] == 0) return PK_MUL;
    if (o[1] == o[3]) return PK_LERP;
    return PK_GEN;
}

/* x / 255 as (x * 257 + 32768) >> 16: no integer divide on the SH4 */
static inline __attribute__((always_inline)) int prod_eval(int kind, const u8* src, int a, int b, int c, int d,
                                                           int scale) {
    int v;

    switch (kind) {
        case PK_COPY: return src[d];
        case PK_MUL: return ((int)src[a] * (int)src[c] * 257 + 32768) >> 16;
        case PK_LERP: v = src[b]; return v + ((((int)src[a] - v) * (int)src[c] * 257 + 32768) >> 16);
        default:
            v = ((((int)src[a] - (int)src[b]) * (int)src[c] * 257 + 32768) >> 16) + (int)src[d];
            v = (v * scale) >> 16;
            return v < 0 ? 0 : (v > 255 ? 255 : v);
    }
}

/* Bilinear tile 1 (sProdBil), separably: each tile-1 row a bake row needs is filtered
   horizontally once into one of two cached rows, then each bake row blends the two. Both
   steps lerp two channels per multiply (R|B and G|A in 16-bit lanes; 255 * 256 fits).
   Filtering every texel in both directions per channel took ~55 ms of a 256 x 256 moss
   bake; the moss is magnified ~8x, so the same two rows repeat for ~8 bake rows. */
#define PROD_M 0x00FF00FFu
static inline u32 prod_lerp2(u32 a, u32 b, u32 f) {
    const u32 g = 256u - f;
    const u32 lo = ((((a & PROD_M) * g + (b & PROD_M) * f) + 0x00800080u) >> 8) & PROD_M;
    const u32 hi = ((((a >> 8) & PROD_M) * g + ((b >> 8) & PROD_M) * f) + 0x00800080u) & ~PROD_M;
    return lo | hi;
}
static u32 __attribute__((aligned(32))) sProdT1H[2][256]; /* horizontally filtered tile-1 rows */
static int sProdT1HRow[2];

static const u32* prod_t1_hrow(int j, int keep, int W, int w1) {
    int slot;

    if (sProdT1HRow[0] == j) return sProdT1H[0];
    if (sProdT1HRow[1] == j) return sProdT1H[1];
    /* replace the cached row that is not `keep` (the other row this bake row uses) */
    slot = (sProdT1HRow[0] == keep) ? 1 : 0;
    {
        const u32* src = (const u32*)sProdT1 + (u32)j * w1;
        u32* dst = sProdT1H[slot];

        for (int x = 0; x < W; x++) dst[x] = prod_lerp2(src[sProdIdx[1][x]], src[sProdIdxB[0][x]], sProdFrac[0][x]);
    }
    sProdT1HRow[slot] = j;
    return sProdT1H[slot];
}

static inline __attribute__((always_inline)) void prod_bake_rows(const ProdBake* pb, int ck, int ak) {
    u32 srcw[4];
    u8* src = (u8*)srcw;
    const int ca = pb->cb[0], cbb = pb->cb[1], cc = pb->cb[2], cd = pb->cb[3];
    const int sa = pb->cs[0], sb = pb->cs[1], sc = pb->cs[2], sd = pb->cs[3];
    const int aa = pb->ab[0], ab = pb->ab[1], ac = pb->ab[2], ad = pb->ab[3];
    const int ic = pb->icc[0], icg = pb->icc[1], icb = pb->icc[2], ia = pb->ia, W = pb->W, w0 = pb->w0, w1 = pb->w1;
    u16* out = sTexDataBuf;

    src[0] = 0;
    src[1] = 255;
    src[2] = pb->plod;
    src[3] = 0;
    srcw[3] = pb->k;
    const u16* idx1 = sProdBil ? sProdIdent : sProdIdx[1];

    sProdT1HRow[0] = sProdT1HRow[1] = -1;
    for (int y = 0; y < pb->H; y++) {
        const u32* r0 = (const u32*)sProdT0 + (u32)sProdIdx[2][y] * w0;
        const u32* r1 = (const u32*)sProdT1 + (u32)sProdIdx[3][y] * w1;

        if (sProdBil) {
            /* bilinear row of tile 1 (see prod_t1_hrow) */
            const u32* ta = prod_t1_hrow(sProdIdx[3][y], -1, W, w1);
            const u32* tb = prod_t1_hrow(sProdIdxB[1][y], sProdIdx[3][y], W, w1);
            const u32 fy = sProdFrac[1][y];

            for (int x = 0; x < W; x++) sProdT1Row[x] = prod_lerp2(ta[x], tb[x], fy);
            r1 = sProdT1Row;
        }

        for (int x = 0; x < W; x++) {
            u32 r, g, b, al;

            srcw[1] = r0[sProdIdx[0][x]];
            srcw[2] = r1[idx1[x]];
            r = (u32)prod_eval(ck, src, ca, cbb, cc, cd, ic);
            g = (u32)prod_eval(ck, src, ca + sa, cbb + sb, cc + sc, cd + sd, icg);
            b = (u32)prod_eval(ck, src, ca + 2 * sa, cbb + 2 * sb, cc + 2 * sc, cd + 2 * sd, icb);
            al = (u32)prod_eval(ak, src, aa, ab, ac, ad, ia);
            *out++ = (u16)((((al * 15u + 128u) >> 8) << 12) | (((r * 15u + 128u) >> 8) << 8) |
                           (((g * 15u + 128u) >> 8) << 4) | ((b * 15u + 128u) >> 8));
        }
    }
}

/* Bakes whose channels each subtract and scale by per-bake constants ((A - K1) * K2 + D,
   A and D texels or constants): the general per-texel evaluation (three multiplies a
   channel, plus the pack) cost ~300 cycles a texel, and the opening's mask re-baked 64x64
   tiles with a scrolling tile 1 every third frame (~6 ms each, ~18 ms a frame in the
   intro). Per channel a table gives (A - K1) * K2 / 255 for every A, and a second one the
   scaled, clamped, 4-bit-packed result for every sum: the same integer arithmetic as
   prod_eval's PK_GEN, two lookups a channel. -DDC_NO_PROD_LUT turns it off. */
static s16 sProdL1[4][256];
static u16 sProdL2[4][768];
static int sProdL2Scale[4] = { -1, -1, -1, -1 };

static inline int prod_const_src(int i) { return i < 4 || i >= 12; }

/* Can every channel go through the tables? (its b and c operands are per-bake constants) */
/* The common scrolling-layer product (South Clock Town's double-scrolled texture: colour
   T0 * T1, alpha lerp(T0A, T1A, PRIM_LOD), every third frame): the same integer results as
   prod_bake_rows(PK_MUL, PK_LERP), worked on the packed texels instead of a byte array. The
   general loop took ~185 cycles a texel here. Returns 0 when the operands are another shape. */
static int prod_bake_rows_mullerp(const ProdBake* pb) {
    const int a = pb->cb[0], c = pb->cb[2];
    const int aa = pb->ab[0], ab = pb->ab[1], ac = pb->ab[2];

    if (pb->cb[1] != 0 || pb->cb[3] != 0 || pb->cs[0] != 1 || pb->cs[2] != 1) return 0;
    if (!((a == 8 && c == 4) || (a == 4 && c == 8))) return 0;
    if (ac != 2 || !((aa == 11 && ab == 7) || (aa == 7 && ab == 11))) return 0;
    {
        const int W = pb->W, w0 = pb->w0, w1 = pb->w1;
        const int plod257 = (int)pb->plod * 257;
        const int aFromT1 = (aa == 11); /* lerp from T0A toward T1A (else T1A toward T0A) */
        const u16* idx1 = sProdBil ? sProdIdent : sProdIdx[1];
        u16* out = sTexDataBuf;

        sProdT1HRow[0] = sProdT1HRow[1] = -1;
        for (int y = 0; y < pb->H; y++) {
            const u32* r0 = (const u32*)sProdT0 + (u32)sProdIdx[2][y] * w0;
            const u32* r1 = (const u32*)sProdT1 + (u32)sProdIdx[3][y] * w1;

            if (sProdBil) {
                const u32* ta = prod_t1_hrow(sProdIdx[3][y], -1, W, w1);
                const u32* tb = prod_t1_hrow(sProdIdxB[1][y], sProdIdx[3][y], W, w1);
                const u32 fy = sProdFrac[1][y];

                for (int x = 0; x < W; x++) sProdT1Row[x] = prod_lerp2(ta[x], tb[x], fy);
                r1 = sProdT1Row;
            }
            for (int x = 0; x < W; x++) {
                const u32 p = r0[sProdIdx[0][x]], q = r1[idx1[x]];
                const int r = ((int)(p & 0xFF) * (int)(q & 0xFF) * 257 + 32768) >> 16;
                const int g = ((int)((p >> 8) & 0xFF) * (int)((q >> 8) & 0xFF) * 257 + 32768) >> 16;
                const int b = ((int)((p >> 16) & 0xFF) * (int)((q >> 16) & 0xFF) * 257 + 32768) >> 16;
                const int pa = (int)(p >> 24), qa = (int)(q >> 24);
                const int from = aFromT1 ? pa : qa, to = aFromT1 ? qa : pa;
                const int al = from + (((to - from) * plod257 + 32768) >> 16);

                *out++ = (u16)(((((u32)al * 15u + 128u) >> 8) << 12) | ((((u32)r * 15u + 128u) >> 8) << 8) |
                               ((((u32)g * 15u + 128u) >> 8) << 4) | (((u32)b * 15u + 128u) >> 8));
            }
        }
    }
    return 1;
}

static int prod_lut_ok(const ProdBake* pb) {
#ifdef DC_NO_PROD_LUT
    return 0;
#endif
    for (int ch = 0; ch < 3; ch++)
        if (!prod_const_src(pb->cb[1] + ch * pb->cs[1]) || !prod_const_src(pb->cb[2] + ch * pb->cs[2])) return 0;
    return prod_const_src(pb->ab[1]) && prod_const_src(pb->ab[2]);
}

static void __attribute__((noinline)) prod_bake_rows_lut(const ProdBake* pb) {
    u32 srcw[4];
    u8* src = (u8*)srcw;
    int ai[4], di[4];
    const int W = pb->W, w0 = pb->w0, w1 = pb->w1;
    u16* out = sTexDataBuf;

    src[0] = 0;
    src[1] = 255;
    src[2] = pb->plod;
    src[3] = 0;
    srcw[3] = pb->k;
    for (int ch = 0; ch < 4; ch++) {
        /* pack positions: alpha 12, red 8, green 4, blue 0 */
        const int shift = ch == 3 ? 12 : 8 - 4 * ch;
        const int a = ch < 3 ? pb->cb[0] + ch * pb->cs[0] : pb->ab[0];
        const int b = ch < 3 ? pb->cb[1] + ch * pb->cs[1] : pb->ab[1];
        const int c = ch < 3 ? pb->cb[2] + ch * pb->cs[2] : pb->ab[2];
        const int d = ch < 3 ? pb->cb[3] + ch * pb->cs[3] : pb->ab[3];
        const int scale = ch < 3 ? pb->icc[ch] : pb->ia;
        const int kb = src[b], kc = src[c];

        for (int t = 0; t < 256; t++) sProdL1[ch][t] = (s16)((((t - kb) * kc * 257 + 32768) >> 16));
        if (sProdL2Scale[ch] != scale) {
            sProdL2Scale[ch] = scale;
            for (int v = -255; v < 768 - 255; v++) {
                int q = (v * scale) >> 16;

                q = q < 0 ? 0 : (q > 255 ? 255 : q);
                sProdL2[ch][v + 255] = (u16)((((u32)q * 15u + 128u) >> 8) << shift);
            }
        }
        ai[ch] = a;
        di[ch] = d;
    }
    const u16 *l2r = sProdL2[0] + 255, *l2g = sProdL2[1] + 255, *l2b = sProdL2[2] + 255, *l2a = sProdL2[3] + 255;
    const s16 *l1r = sProdL1[0], *l1g = sProdL1[1], *l1b = sProdL1[2], *l1a = sProdL1[3];
    const int ar = ai[0], ag = ai[1], ab = ai[2], aa = ai[3], dr = di[0], dg = di[1], db = di[2], da = di[3];
    const u16* idx1 = sProdBil ? sProdIdent : sProdIdx[1];

    sProdT1HRow[0] = sProdT1HRow[1] = -1;
    for (int y = 0; y < pb->H; y++) {
        const u32* r0 = (const u32*)sProdT0 + (u32)sProdIdx[2][y] * w0;
        const u32* r1 = (const u32*)sProdT1 + (u32)sProdIdx[3][y] * w1;

#define PROD_LUT_TEXEL()                                                                                   \
    (u16)(l2r[l1r[src[ar]] + src[dr]] | l2g[l1g[src[ag]] + src[dg]] | l2b[l1b[src[ab]] + src[db]] |        \
          l2a[l1a[src[aa]] + src[da]])
        if (sProdBil) {
            /* the vertical blend of the two filtered tile-1 rows is done per texel here
               (was a separate pass through a row buffer); none on rows on a texel */
            const u32* ta = prod_t1_hrow(sProdIdx[3][y], -1, W, w1);
            const u32* tb = prod_t1_hrow(sProdIdxB[1][y], sProdIdx[3][y], W, w1);
            const u32 fy = sProdFrac[1][y];

            if (fy == 0) {
                for (int x = 0; x < W; x++) {
                    srcw[1] = r0[sProdIdx[0][x]];
                    srcw[2] = ta[x];
                    *out++ = PROD_LUT_TEXEL();
                }
            } else {
                for (int x = 0; x < W; x++) {
                    srcw[1] = r0[sProdIdx[0][x]];
                    srcw[2] = prod_lerp2(ta[x], tb[x], fy);
                    *out++ = PROD_LUT_TEXEL();
                }
            }
        } else {
            for (int x = 0; x < W; x++) {
                srcw[1] = r0[sProdIdx[0][x]];
                srcw[2] = r1[idx1[x]];
                *out++ = PROD_LUT_TEXEL();
            }
        }
#undef PROD_LUT_TEXEL
    }
}

/* At most one large bake per frame (~50 ms each): when several moss walls came into view
   at once their bakes stacked into one stall of 200 ms or more. A further large bake in the
   same frame is made at the reduced size, marked provisional, and redone at full size on
   the next frame that draws it and has not baked a large one yet. */
static u32 sBigBakeFrame = 0xFFFFFFFFu;

#ifdef DC_PROD_TRACE
static int gDcProdKinds;
#endif
static TextureCacheEntry* product_texture(void) {
    u32 fam, key = prod_key_now(&fam), frame = sDbgFrameNo;
    ProdSlot* upgrade = NULL;
    ProdSlot* victim = NULL;
    ProdSlot* victimLarge = NULL;
    ProdSlot* recent = NULL;
    ProdSlot* older = NULL; /* the family's latest bake, however old */
    static u32 sRefreshFrame, sRefreshN;

    if (prod_mul_ok()) {
        sProdMulPass = 1;
        return NULL;
    }

    for (int i = 0; i < PROD_SLOTS; i++) {
        ProdSlot* p = &sProd[i];
        /* Large bakes (over PROD_MAX_TEXELS: Clock Town's 256 x 256 moss walls, ~100 ms each)
           stay much longer: dropped after 120 idle frames and reused by any small bake two
           frames after leaving the screen, every wall re-baked each time it came back into
           view, a 100 ms stall each (a 60 s walk re-baked them a dozen times). */
        const int large = p->bytes > PROD_MAX_TEXELS * 2;

        if (p->key == key) {
            p->lastFrame = frame;
            if (p->provisional && sBigBakeFrame != frame && p->bakeFrame != frame) {
                upgrade = p; /* re-bake at full size below */
                break;
            }
            return &p->e;
        }
        if (p->key && p->fam == fam && p->bakeFrame + 3u > frame && (!recent || p->bakeFrame > recent->bakeFrame))
            recent = p;
        if (p->key && p->fam == fam && (!older || p->bakeFrame > older->bakeFrame)) older = p;
        if (p->key && p->lastFrame + (large ? 1200u : 120u) < frame) p->key = 0; /* idle: let the source change under it */
        /* Reusable once the PVR is done with it: not drawn in the last two frames (large: 600). */
        if (p->bytes == 0 || p->lastFrame + 2u < frame) {
            ProdSlot** v = (large && p->key != 0 && p->lastFrame + 600u >= frame) ? &victimLarge : &victim;

            if (*v == NULL || (p->key == 0 && (*v)->key != 0) ||
                ((p->key == 0) == ((*v)->key == 0) && p->lastFrame < (*v)->lastFrame))
                *v = p;
        }
    }
    if (victim == NULL) victim = victimLarge; /* every other slot busy: take a large one after all */
    if (upgrade) {
        victim = upgrade;
        recent = NULL;
    }
    /* A scrolling texture (the opening's spotlights scroll tile 1 every frame) re-bakes
       at most every third frame; in between the latest bake is drawn. Re-bakes of a family
       already drawn are also capped at two a frame, so several cells that bake together
       (the title card's six flames) spread over frames instead of stacking in one. */
    if (!recent && older && !upgrade) {
        if (sRefreshFrame != frame) {
            sRefreshFrame = frame;
            sRefreshN = 0;
        }
        if (sRefreshN >= 2) recent = older;
        else sRefreshN++;
    }
    if (recent) {
        recent->lastFrame = frame;
        return &recent->e;
    }
    if (victim == NULL) return NULL;

    const TileDescriptor* t0 = &sTiles[0];
    const TileDescriptor* t1 = &sTiles[1];
    int w0 = t0->width, h0 = t0->height, w1 = t1->width, h1 = t1->height, mirU, mirV;

    uint64_t bakeT0 = timer_ns_gettime64();
    if (!prod_decode_cached(0) || !prod_decode_cached(1)) return NULL;
#ifdef DC_PROD_TRACE
    const uint64_t bakeTdec = timer_ns_gettime64();
    uint64_t bakeTidx = 0, bakeTrows = 0;
#endif
    int W = prod_axis(w0, t0->texCms, t0->shifts, w1, t1->texCms, t1->shifts, &mirU);
    int H = prod_axis(h0, t0->texCmt, t0->shiftt, h1, t1->texCmt, t1->shiftt, &mirV);
    int maxTexels = PROD_MAX_TEXELS;
    if (W * H > PROD_MAX_TEXELS && W * H <= PROD_MAX_TEXELS_LARGE) {
        int large = 0;

        for (int i = 0; i < PROD_SLOTS; i++) {
            const ProdSlot* p = &sProd[i];

            if (p != victim && p->key != 0 && p->bytes > PROD_MAX_TEXELS * 2 && p->lastFrame + 60u >= frame) large++;
        }
        if (large < PROD_LARGE_SLOTS) maxTexels = PROD_MAX_TEXELS_LARGE;
    }
    int provisional = 0;
    if (maxTexels > PROD_MAX_TEXELS && W * H > PROD_MAX_TEXELS) {
        if (sBigBakeFrame == frame) {
            maxTexels = PROD_MAX_TEXELS; /* one large bake per frame: this one later */
            provisional = 1;
        } else {
            sBigBakeFrame = frame;
        }
    }
    if (W * H > maxTexels) { H = (t0->texCmt & 1) && !(t0->texCmt & 2) ? h0 * 2 : h0; mirV = H > h0; }
    if (W * H > maxTexels) { W = (t0->texCms & 1) && !(t0->texCms & 2) ? w0 * 2 : w0; mirU = W > w0; }
    if (W * H > maxTexels) { W = w0; H = h0; mirU = mirV = 0; }
    if (W > 256 || H > 256) return NULL;

    /* Per-column / per-row source indices. S = (x + uls0) / f0; x1 = S * f1 - uls1. */
    {
        float rs = prod_shift(t1->shifts) / prod_shift(t0->shifts);
        float rt = prod_shift(t1->shiftt) / prod_shift(t0->shiftt);
        float os = (float)t0->uls * 0.25f * rs - (float)t1->uls * 0.25f;
        float ot = (float)t0->ult * 0.25f * rt - (float)t1->ult * 0.25f;

        /* bilinear tile 1 when it is magnified (under ~0.75 of its texels per bake texel on an
           axis) and the draw filters (G_TF_BILERP or AVERAGE) */
        sProdBil = (((sOtherModeH >> 12) & 3) != 0) && (rs < 0.75f || rt < 0.75f);
        for (int x = 0; x < W; x++) {
            float f = ((float)x + 0.5f) * rs + os;
            int xi = (int)f - (f < 0.0f && f != (float)(int)f);

            sProdIdx[0][x] = (u16)prod_wrap(x, w0, mirU ? 1 : (t0->texCms & 2));
            sProdIdx[1][x] = (u16)prod_wrap(xi, w1, t1->texCms);
            if (sProdBil) {
                float u = f - 0.5f; /* texel centres at i + 0.5 */
                int i0 = (int)u - (u < 0.0f && u != (float)(int)u);

                sProdIdx[1][x] = (u16)prod_wrap(i0, w1, t1->texCms);
                sProdIdxB[0][x] = (u16)prod_wrap(i0 + 1, w1, t1->texCms);
                sProdFrac[0][x] = (u16)((u - (float)i0) * 256.0f + 0.5f);
                sProdIdent[x] = (u16)x;
            }
        }
        for (int y = 0; y < H; y++) {
            float f = ((float)y + 0.5f) * rt + ot;
            int yi = (int)f - (f < 0.0f && f != (float)(int)f);

            sProdIdx[2][y] = (u16)prod_wrap(y, h0, mirV ? 1 : (t0->texCmt & 2));
            sProdIdx[3][y] = (u16)prod_wrap(yi, h1, t1->texCmt);
            if (sProdBil) {
                float v = f - 0.5f;
                int j0 = (int)v - (v < 0.0f && v != (float)(int)v);

                sProdIdx[3][y] = (u16)prod_wrap(j0, h1, t1->texCmt);
                sProdIdxB[1][y] = (u16)prod_wrap(j0 + 1, h1, t1->texCmt);
                sProdFrac[1][y] = (u16)((v - (float)j0) * 256.0f + 0.5f);
            }
        }
    }

    {
        /* Integer evaluation. Every operand is a byte of one per-texel source vector
           (0, 255, PRIM_LOD, -, tile 0 RGBA, tile 1 RGBA); colour operands that are
           texels step by channel. prod_bake_rows is instantiated per (colour shape,
           alpha shape) so the texel loop has no branches: a switch per channel had
           compiled to ~240 cycles per texel. */
        static const float one[4] = { 1, 1, 1, 1 };
        float da = po_eval(sProdOps + 4, 1, 3, one, one);
        ProdBake pb;
#ifdef DC_PROD_TRACE
        bakeTidx = timer_ns_gettime64();
#endif

        /* Per channel F(1): a constant bake divides by the CLAMPED value, as the vertex
           colour (get_combiner_color clamps cycle 0) carries clamp(F(1)). */
        for (int ch = 0; ch < 3; ch++) {
            float dc = po_eval(sProdOps, 0, ch, one, one);

            if (sProdConst && dc > 1.0f) dc = 1.0f;
            pb.icc[ch] = (int)(65536.0f / (dc > 0.001f ? dc : 1.0f));
        }
        pb.ia = (int)(65536.0f / (da > 0.001f ? da : 1.0f));
        pb.k = 0;
        if (sProdConst) {
            const float* kc = sProdConst == PO_P ? sPrimColor : sEnvColor;

            for (int ch = 0; ch < 4; ch++) {
                int v = (int)(kc[ch] * 255.0f + 0.5f);

                pb.k |= (u32)(v < 0 ? 0 : v > 255 ? 255 : v) << (8 * ch);
            }
        }
        for (int k = 0; k < 4; k++) {
            u8 oc = sProdOps[k], oa = sProdOps[4 + k];
            const int kconst = sProdConst && (oc == PO_P || oc == PO_E);

            pb.cb[k] = kconst ? 12 : (oc == PO_ONE || po_isn(oc)) ? 1 : oc == PO_PLOD ? 2 : oc == PO_T0 ? 4 : oc == PO_T1 ? 8
                     : oc == PO_T0A ? 7 : oc == PO_T1A ? 11 : 0;
            pb.cs[k] = (oc == PO_T0 || oc == PO_T1 || kconst) ? 1 : 0;
            pb.ab[k] = (oa == PO_ONE || oa == PO_N) ? 1 : oa == PO_PLOD ? 2 : (oa == PO_T0 || oa == PO_T0A) ? 7
                     : (oa == PO_T1 || oa == PO_T1A) ? 11 : 0;
        }
        {
            int pl = (int)(sPrimLodFrac * 255.0f + 0.5f);
            pb.plod = (u8)(pl < 0 ? 0 : (pl > 255 ? 255 : pl));
        }
        pb.W = W;
        pb.H = H;
        pb.w0 = w0;
        pb.w1 = w1;
        {
            int ck = (pb.icc[1] == pb.icc[0] && pb.icc[2] == pb.icc[0]) ? prod_kind(pb.cb, pb.icc[0]) : PK_GEN,
                ak = prod_kind(pb.ab, pb.ia);

#ifdef DC_PROD_TRACE
            gDcProdKinds = ck * 16 + ak * 2 + ((ck == PK_GEN || ak == PK_GEN) && prod_lut_ok(&pb));
#endif
            if (ck == PK_MUL && ak == PK_LERP && pb.icc[0] == 65536 && pb.ia == 65536 && prod_bake_rows_mullerp(&pb)) {
#ifdef DC_PROD_MULLERP_CHECK
                /* -DDC_PROD_MULLERP_CHECK: bake again the general way and compare */
                static u16 sFastOut[256 * 256];
                static u32 sChecks, sBad;

                memcpy(sFastOut, sTexDataBuf, (size_t)W * H * 2);
                prod_bake_rows(&pb, PK_MUL, PK_LERP);
                sChecks++;
                if (memcmp(sFastOut, sTexDataBuf, (size_t)W * H * 2) != 0 && sBad++ < 10)
                    printf("PRODMULLERP mismatch %dx%d\n", W, H);
                if ((sChecks & 63) == 0) printf("PRODMULLERP %u checks, %u mismatches\n", (unsigned)sChecks, (unsigned)sBad);
#endif
            } else if ((ck == PK_GEN || ak == PK_GEN) && prod_lut_ok(&pb)) {
                prod_bake_rows_lut(&pb);
#ifdef DC_PROD_LUT_CHECK
                /* -DDC_PROD_LUT_CHECK: bake again the general way and compare */
                {
                    static u16 sLutOut[256 * 256];
                    static u32 sChecks, sBad;

                    memcpy(sLutOut, sTexDataBuf, (size_t)W * H * 2);
                    switch (ck * 4 + ak) {
#define PB_CASE(c, a) case (c) * 4 + (a): prod_bake_rows(&pb, (c), (a)); break;
                        PB_CASE(0, 0) PB_CASE(0, 1) PB_CASE(0, 2) PB_CASE(0, 3)
                        PB_CASE(1, 0) PB_CASE(1, 1) PB_CASE(1, 2) PB_CASE(1, 3)
                        PB_CASE(2, 0) PB_CASE(2, 1) PB_CASE(2, 2) PB_CASE(2, 3)
                        PB_CASE(3, 0) PB_CASE(3, 1) PB_CASE(3, 2) PB_CASE(3, 3)
#undef PB_CASE
                    }
                    sChecks++;
                    if (memcmp(sLutOut, sTexDataBuf, (size_t)W * H * 2) != 0 && sBad++ < 10)
                        printf("PRODLUT mismatch %dx%d ck %d ak %d\n", W, H, ck, ak);
                    if ((sChecks & 255) == 0) printf("PRODLUT %u checks, %u mismatches\n", (unsigned)sChecks, (unsigned)sBad);
                }
#endif
            } else switch (ck * 4 + ak) {
#define PB_CASE(c, a) case (c) * 4 + (a): prod_bake_rows(&pb, (c), (a)); break;
                PB_CASE(0, 0) PB_CASE(0, 1) PB_CASE(0, 2) PB_CASE(0, 3)
                PB_CASE(1, 0) PB_CASE(1, 1) PB_CASE(1, 2) PB_CASE(1, 3)
                PB_CASE(2, 0) PB_CASE(2, 1) PB_CASE(2, 2) PB_CASE(2, 3)
                PB_CASE(3, 0) PB_CASE(3, 1) PB_CASE(3, 2) PB_CASE(3, 3)
#undef PB_CASE
            }
        }
    }
#ifdef DC_CC_TRACE
    {
        static int sDumped;

        if (W * H >= 4096 && sDumped < 2) {
            sDumped++;
            printf("PRODDUMP %d %d\n", W, H);
            for (int y = 0; y < H; y++) {
                char line[260];
                for (int x = 0; x < W; x++) line[x] = "0123456789ABCDEF"[sTexDataBuf[y * W + x] >> 12];
                line[W] = 0;
                printf("PD %s\n", line);
            }
        }
    }
#endif
#ifdef DC_PROD_TRACE
    bakeTrows = timer_ns_gettime64();
#endif
    vismono_bake_texels(sTexDataBuf, (u32)(W * H), PVR_TXRFMT_ARGB4444);

    u32 pw = next_pot((u32)W), ph = next_pot((u32)H);
    if (pw < 8) pw = 8;
    if (ph < 8) ph = 8;
    if ((u32)W != pw || (u32)H != ph) pad_texture_to_pow2(sTexDataBuf, W, H, pw, ph);

    u32 bytes = pw * ph * 2;
    if (victim->bytes != bytes) {
        if (victim->e.id) pvr_mem_free(victim->e.id);
        victim->e.id = bake_vram_alloc(victim, bytes);
        victim->bytes = victim->e.id ? bytes : 0;
        if (!victim->e.id) { victim->key = 0; return NULL; }
    }
#ifdef DC_PROD_DEBUG_TINT
    /* -DDC_PROD_DEBUG_TINT: every product bake is solid magenta (to see what is baked) */
    for (u32 k = 0; k < pw * ph; k++) sTexDataBuf[k] = 0xFF0F;
#endif
    dc_txr_load16(sTexDataBuf, (pvr_ptr_t)victim->e.id, pw, ph);
    gDcProdBakes++;
    gDcProdBakeNs += timer_ns_gettime64() - bakeT0;
#ifdef DC_PERF
    if (W * H > PROD_MAX_TEXELS)
        printf("BIGBAKE f%u %dx%d bil %d %.2fms a0 %08X a1 %08X t0 %dx%d f%d/%d sh %u,%u cm %u,%u uls %u,%u t1 %dx%d f%d/%d sh %u,%u cm %u,%u uls %u,%u "
               "comb %08X%08X oml %08X omh %08X list %d tr %d ops %d%d%d%d/%d%d%d%d const %d\n", (unsigned)frame, W, H, sProdBil,
               (double)(timer_ns_gettime64() - bakeT0) / 1e6, (unsigned)prod_tile_addr(0), (unsigned)prod_tile_addr(1),
               w0, h0, t0->fmt, t0->siz, t0->shifts, t0->shiftt, t0->texCms, t0->texCmt, t0->uls, t0->ult,
               w1, h1, t1->fmt, t1->siz, t1->shifts, t1->shiftt, t1->texCms, t1->texCmt, t1->uls, t1->ult,
               (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode, (unsigned)sOtherModeL, (unsigned)sOtherModeH,
               sPvrCurrentList, sTrBuffering, sProdOps[0], sProdOps[1], sProdOps[2], sProdOps[3], sProdOps[4],
               sProdOps[5], sProdOps[6], sProdOps[7], sProdConst);

#endif
#ifdef DC_PROD_TRACE_A0
    /* -DDC_PROD_TRACE_A0: only bakes drawn at PRIM alpha 0, with why they were not skipped */
    if (sPrimColor[3] < 0.5f / 255.0f) {
        extern int gDcProdCaller;
        printf("PRODA0 f%u caller %d invisOk %d invis %d blend %d zw %d ortho %d ad1 %d ac1 %d mt %d\n",
               (unsigned)frame, gDcProdCaller, sInvisOk, sInvis, sBlendingEnabled, sDepthWriteEnabled, sIsOrtho,
               sCombinerState.ad1, sCombinerState.ac1, sMultiTexEnabled);
    }
#endif
#ifdef DC_PROD_TRACE
    /* -DDC_PROD_TRACE: every bake, with its time, to see what re-bakes and why */
    printf("PRODPARTS dec %.2f idx %.2f rows %.2f upload %.2f ms bil %d ck %d ak %d lut %d ops %d%d%d%d/%d%d%d%d const %d cb %d%d%d%d ab %d%d%d%d\n",
           (double)(bakeTdec - bakeT0) / 1e6,
           (double)(bakeTidx - bakeTdec) / 1e6, (double)(bakeTrows - bakeTidx) / 1e6,
           (double)(timer_ns_gettime64() - bakeTrows) / 1e6, sProdBil, gDcProdKinds >> 4, (gDcProdKinds >> 1) & 7,
           gDcProdKinds & 1, sProdOps[0], sProdOps[1], sProdOps[2], sProdOps[3], sProdOps[4], sProdOps[5], sProdOps[6],
           sProdOps[7], sProdConst, 0, 0, 0, 0, 0, 0, 0, 0);
    printf("PRODBK f%u %.2fms %dx%d a0 %08X a1 %08X uls %u,%u ult %u,%u prov %d upg %d key %08X fam %08X comb %08X%08X "
           "blend %d at %d tr %d pt %d list %d oml %08X prim %02X%02X%02X%02X env %02X%02X%02X%02X plod %02X\n",
           (unsigned)frame, (double)(timer_ns_gettime64() - bakeT0) / 1e6, W, H, (unsigned)prod_tile_addr(0),
           (unsigned)prod_tile_addr(1), (unsigned)t0->uls, (unsigned)t1->uls, (unsigned)t0->ult, (unsigned)t1->ult,
           provisional, upgrade != NULL, (unsigned)key, (unsigned)fam, (unsigned)(sCombineMode >> 32),
           (unsigned)sCombineMode, sBlendingEnabled, sAlphaTestEnabled, sTrBuffering, sPtBuffering, sPvrCurrentList,
           (unsigned)sOtherModeL, (int)(sPrimColor[0] * 255), (int)(sPrimColor[1] * 255), (int)(sPrimColor[2] * 255),
           (int)(sPrimColor[3] * 255), (int)(sEnvColor[0] * 255), (int)(sEnvColor[1] * 255), (int)(sEnvColor[2] * 255),
           (int)(sEnvColor[3] * 255), (int)(sPrimLodFrac * 255));
#endif
#ifdef DC_CC_TRACE
    if (gDcProdBakes < 400)
        printf("PRODBAKE f%u %dx%d (t0 %dx%d t1 %dx%d) a0 %08X a1 %08X uls1 %u ult1 %u comb %08X%08X\n", (unsigned)frame, W, H,
               w0, h0, w1, h1, (unsigned)prod_tile_addr(0), (unsigned)prod_tile_addr(1), (unsigned)t1->uls,
               (unsigned)t1->ult, (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode);
#endif

    TexHandle id = victim->e.id;
    memset(&victim->e, 0, sizeof(victim->e));
    victim->e.id = id;
    victim->e.fmt = G_IM_FMT_IA; /* ARGB4444 */
    victim->e.siz = G_IM_SIZ_8b;
    victim->e.width = (u32)W;
    victim->e.height = (u32)H;
    victim->e.pad[0] = 1;
    victim->e.pad[1] = (u8)((mirU ? 1 : 0) | (mirV ? 2 : 0));
    victim->e.pow2Info.u_scale = (float)w0 / (float)pw; /* /tile width = 1 / padded width */
    victim->e.pow2Info.v_scale = (float)h0 / (float)ph;
    victim->e.pow2Info.padded_w = pw;
    victim->e.pow2Info.padded_h = ph;
    victim->key = key;
    victim->fam = fam;
    victim->bakeFrame = frame;
    victim->provisional = (u32)provisional;
    victim->lastFrame = frame;
    victim->a0 = prod_tile_addr(0);
    victim->a1 = prod_tile_addr(1);
    return &victim->e;
}

/* ---- recoloured textures (modes 1/2) ----
   Their colours can change every frame (fairies pulse), so each key would leave a new
   entry in the main texture cache until VRAM ran out. They live in a fixed slot pool
   instead, reused once a slot has not been drawn for two frames (the PVR is done with
   it). Output is ARGB4444 like the product bakes. */

/* At most this many new bakes a frame for textures that already have an older bake of
   different colours (-DDC_REC_BAKE_BUDGET=N; 0 = no limit). Clock Town's sky backdrop is 10
   tiles of two 32x32 textures whose colours follow the time of day: each time one channel
   crossed a level, all 20 re-baked in the same frame (South Clock Town: 24 times in 400
   frames, a few ms each time, enough to make that frame late). Over the limit a texture
   keeps its previous bake, one colour level off, for the frame or two until its turn. */
#ifndef DC_REC_BAKE_BUDGET
#define DC_REC_BAKE_BUDGET 4
#endif
static u32 sRecBakeFrame, sRecBakesThisFrame;

static TextureCacheEntry* recolor_texture(int t) {
    const TileDescriptor* t0 = &sTiles[t];
    u8* dec = t ? sProdT1 : sProdT0;
    u32 w[8], key = 2166136261u, fam, frame = sDbgFrameNo;
    ProdSlot* victim = NULL;
    ProdSlot* older = NULL;
    int n = 0;

    if ((t0->fmt == G_IM_FMT_CI) && sTlutDirty) {
        sTlutChecksum = compute_tlut_checksum();
        sTlutDirty = 0;
    }
    w[n++] = prod_tile_addr(t);
    w[n++] = t0->fmt | (t0->siz << 4) | (t0->palette << 8);
    w[n++] = (u32)t0->width | ((u32)t0->height << 16);
    w[n++] = t0->src_stride;
    w[n++] = (t0->fmt == G_IM_FMT_CI) ? sTlutChecksum : 0;
    w[n++] = (u32)sRecolorMode;
    w[n++] = sVisMonoCur;
    for (int i = 0; i < n; i++) key = (key ^ w[i]) * 16777619u;
    fam = key | 1; /* the same texture and use, any colours */
    key = ((key ^ sTexRecolor) * 16777619u) | 1;

    /* Hits (the usual case: the same textures and colours as last frame) go through a small
       direct-mapped index instead of the scan below, which stays for misses (it also ages
       slots out and picks the one to reuse). A stale index entry is caught by the key check. */
    {
        static u8 sRecIdx[64];
        ProdSlot* p = &sRec[sRecIdx[(key >> 7) & 63]];

        if (p->key == key) {
            p->lastFrame = frame;
            return &p->e;
        }
        for (int i = 0; i < REC_SLOTS; i++) {
            if (sRec[i].key == key) {
                sRecIdx[(key >> 7) & 63] = (u8)i;
                sRec[i].lastFrame = frame;
                return &sRec[i].e;
            }
        }
    }

    for (int i = 0; i < REC_SLOTS; i++) {
        ProdSlot* p = &sRec[i];

        if (p->key == key) {
            p->lastFrame = frame;
            return &p->e;
        }
        if (p->key && p->fam == fam && (older == NULL || p->bakeFrame > older->bakeFrame)) older = p;
        if (p->key && p->lastFrame + 120u < frame) p->key = 0;
        if (p->bytes == 0 || p->lastFrame + 2u < frame) {
            if (victim == NULL || (p->key == 0 && victim->key != 0) ||
                ((p->key == 0) == (victim->key == 0) && p->lastFrame < victim->lastFrame))
                victim = p;
        }
    }
    if (sRecBakeFrame != frame) {
        sRecBakeFrame = frame;
        sRecBakesThisFrame = 0;
    }
    if (older != NULL && DC_REC_BAKE_BUDGET > 0 && sRecBakesThisFrame >= DC_REC_BAKE_BUDGET) {
        older->lastFrame = frame;
        return &older->e;
    }
    if (victim == NULL) return NULL;
#ifdef DC_REC_TRACE
    if (sDbgFrameNo >= 700 && sDbgFrameNo < 720)
        printf("RECTRACE slot f%u t%d addr %08X %dx%d key %08X fam %08X older %d victimkey %08X A %.3f %.3f %.3f B %.3f %.3f %.3f\n",
               (unsigned)frame, t, (unsigned)prod_tile_addr(t), t0->width, t0->height, (unsigned)key, (unsigned)fam,
               older != NULL, (unsigned)victim->key, (double)sRecolorA[0], (double)sRecolorA[1], (double)sRecolorA[2],
               (double)sRecolorB[0], (double)sRecolorB[1], (double)sRecolorB[2]);
#endif

    int w0 = t0->width, h0 = t0->height, opaque;
    if (!prod_decode_cached(t)) return NULL;
    sRecBakesThisFrame++;
    {
        int A[3], D[3];
        u16* out = sTexDataBuf;

        for (int i = 0; i < 3; i++) {
            A[i] = (int)(sRecolorB[i] * 255.0f + 0.5f);
            D[i] = (int)(sRecolorA[i] * 255.0f + 0.5f) - A[i];
        }
        /* A fully opaque source bakes to RGB565: 4-bit colour left 2-3 levels across a dark
           gradient, and the night sky's top turned into a flat grey-blue band with a
           curved edge (the step to the next level). */
        opaque = 1;
        for (int k = 0; k < w0 * h0 && opaque; k++) opaque = dec[k * 4 + 3] == 255;
#ifndef DC_NO_REC_LUT
        /* Each output field depends on one 8-bit input channel only: tables of the packed
           field per channel value (768-1024 entries) instead of the formula per texel
           (Clock Town's sky re-bakes ~1.25 32x32 tiles a frame as its colours drift). */
        {
            /* in the decode staging buffer (16 KB, idle once prod_decode_cached above is done):
               no new static memory */
            u16 (*const sL)[256] = (u16 (*)[256])(void*)sProdRaw;


            for (int c = 0; c < 3; c++) {
                for (int x = 0; x < 256; x++) {
                    int v = A[c] + ((D[c] * x * 257 + 32768) >> 16);
                    const u32 q = (u32)(v < 0 ? 0 : (v > 255 ? 255 : v));

                    if (opaque)
                        sL[c][x] = (u16)(c == 0   ? ((q * 31u + 128u) >> 8) << 11
                                         : c == 1 ? ((q * 63u + 128u) >> 8) << 5
                                                  : (q * 31u + 128u) >> 8);
                    else
                        sL[c][x] = (u16)(((q * 15u + 128u) >> 8) << (8 - 4 * c));
                }
            }
            if (opaque) {
                for (int k = 0; k < w0 * h0; k++) {
                    const u8* p = dec + k * 4;
                    *out++ = sL[0][p[0]] | sL[1][p[1]] | sL[2][p[2]];
                }
            } else {
                for (int x = 0; x < 256; x++) sL[3][x] = (u16)((((u32)x * 15u + 128u) >> 8) << 12);
                for (int k = 0; k < w0 * h0; k++) {
                    const u8* p = dec + k * 4;
                    *out++ = sL[3][p[3]] | sL[0][p[0]] | sL[1][p[1]] | sL[2][p[2]];
                }
            }
        }
#else
        for (int k = 0; k < w0 * h0; k++) {
            const u8* p = dec + k * 4;
            u32 q[3];

            for (int c = 0; c < 3; c++) {
                int v = A[c] + ((D[c] * (int)p[c] * 257 + 32768) >> 16);

                q[c] = (u32)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
            if (opaque) {
                *out++ = (u16)((((q[0] * 31u + 128u) >> 8) << 11) | (((q[1] * 63u + 128u) >> 8) << 5) |
                               ((q[2] * 31u + 128u) >> 8));
            } else {
                *out++ = (u16)((((u32)p[3] * 15u + 128u) >> 8) << 12 | (((q[0] * 15u + 128u) >> 8) << 8) |
                               (((q[1] * 15u + 128u) >> 8) << 4) | ((q[2] * 15u + 128u) >> 8));
            }
        }
#endif
    }
    gDcRecolorBakes++;
#ifdef DC_CC_TRACE
    if (gDcRecolorBakes < 400)
        printf("RECBAKE f%u t%d addr %08X %dx%d A %.2f %.2f %.2f B %.2f %.2f %.2f key %08X\n", (unsigned)frame, t,
               (unsigned)prod_tile_addr(t), w0, h0, (double)sRecolorA[0], (double)sRecolorA[1], (double)sRecolorA[2],
               (double)sRecolorB[0], (double)sRecolorB[1], (double)sRecolorB[2], (unsigned)key);
#endif
    vismono_bake_texels(sTexDataBuf, (u32)(w0 * h0), opaque ? PVR_TXRFMT_RGB565 : PVR_TXRFMT_ARGB4444);

    u32 pw = next_pot((u32)w0), ph = next_pot((u32)h0);
    if (pw < 8) pw = 8;
    if (ph < 8) ph = 8;
    if (pw > 256 || ph > 256) return NULL;
    if ((u32)w0 != pw || (u32)h0 != ph) pad_texture_to_pow2(sTexDataBuf, w0, h0, pw, ph);

    u32 bytes = pw * ph * 2;
    if (victim->bytes != bytes) {
        if (victim->e.id) pvr_mem_free(victim->e.id);
        victim->e.id = bake_vram_alloc(victim, bytes);
        victim->bytes = victim->e.id ? bytes : 0;
        if (!victim->e.id) { victim->key = 0; return NULL; }
    }
    dc_txr_load16(sTexDataBuf, (pvr_ptr_t)victim->e.id, pw, ph);

    TexHandle id = victim->e.id;
    memset(&victim->e, 0, sizeof(victim->e));
    victim->e.id = id;
    victim->e.fmt = opaque ? G_IM_FMT_YUV : G_IM_FMT_IA; /* RGB565 : ARGB4444 */
    victim->e.siz = G_IM_SIZ_8b;
    victim->e.width = (u32)w0;
    victim->e.height = (u32)h0;
    victim->e.pad[0] = 1;
    victim->e.pow2Info.u_scale = (float)w0 / (float)pw;
    victim->e.pow2Info.v_scale = (float)h0 / (float)ph;
    victim->e.pow2Info.padded_w = pw;
    victim->e.pow2Info.padded_h = ph;
    victim->key = key;
    victim->fam = fam;
    victim->bakeFrame = frame;
    victim->lastFrame = frame;
    victim->a0 = prod_tile_addr(t);
    victim->a1 = 0;
    return &victim->e;
}

static TextureCacheEntry* get_texture(u32 addr, u32 fmt, u32 siz, u32 width, u32 height, u32 line, u32 cms, u32 cmt, u32 palette,
                          u32 src_stride) {
    PROF_BEGIN(sPF_Tex);
    (void)cms; (void)cmt; /* wrap modes read from sTiles[] in header builder */

    void* src_data = pc_resolve_addr(addr);
    if (!src_data || width == 0 || height == 0) {
        PROF_END(sPF_Tex);
        return (TextureCacheEntry*)NULL;
    }

    u32 phys_addr = (u32)(uintptr_t)src_data;

    // Compute TLUT checksum once if needed
    if (fmt == G_IM_FMT_CI && sTlutDirty) {
        sTlutChecksum = compute_tlut_checksum();
        sTlutDirty = 0;
    }

    u32 hash = tex_hash(phys_addr, width, height);
    /* Single-compare match key: address (32-byte granularity) + palette. Address
       uniquely identifies fmt/siz/width/height/line, so they're not in the key. */
    /* Byte-exact address (28 bits cover DC RAM) + palette. The key was the address at
       32-byte granularity, so a texture the game scrolls by moving its address a few bytes
       a frame (the cloud ring around the moon over Deku Palace) kept hitting the old
       entry and only moved every 32 bytes: it jerked instead of turning smoothly. */
    u32 newkey = ((phys_addr & 0x0FFFFFFFu) << 4) | (palette & 0xF);
    TextureCacheEntry** node = &sTextureCache.hashmap[hash];
    TextureCacheEntry* dirtyNode = NULL;

    uintptr_t last_node = &sTextureCache.pool[sTextureCache.pool_pos];
    while ((*node) != NULL && ((uintptr_t)(*node) < last_node)) {
        __builtin_prefetch((*node)->next);
        TextureCacheEntry* e = (*node);
        if (e->key == newkey) {
            /* Check for a dirty entry at this key — may later reuse its slot + PVR VRAM */
            if (e->dirty) {
                dirtyNode = e;
                break;
            } else {
                /* tlutType is subsumed by tlutVersion: the checksum is computed over
                   the already-type-converted sTLUT[], so type is baked into it. */
                if (e->tlutVersion == (((fmt == G_IM_FMT_CI) ? sTlutChecksum : 0) ^ sGetTexRecolor ^ VISMONO_TEX_SALT)) {
                    sLastTexAddr = phys_addr;
                    sLastTexFmt = fmt;
                    sLastTexSiz = siz;
                    sLastTexWidth = width;
                    sLastTexHeight = height;
                    sLastTexLine = line;
                    sLastTexPalette = palette;
                    sLastTexResult = e->id;
                    return e;
                }
            }
        }

        node = &(*node)->next;
    }

/*    if (!dirtyNode && sTextureCache.pool_pos >= TEX_HASH_SIZE) {
        printf("emergency, the pool is full!\n");
        flush_texture_cache();
        return NULL;
    }*/

    int newSlot = 0; /* the entry was taken from the end of the pool just now */
    if (dirtyNode) {
        *node = dirtyNode;
    } else {
        *node = &sTextureCache.pool[sTextureCache.pool_pos++];
        (*node)->next = NULL;
        newSlot = 1;
    }

    /* True cache miss — must decode + upload */
#ifdef DC_HITCH_LOG
    {
        extern u32 gDcHitchMissAddr[8], gDcHitchMissN;
        if (gDcHitchMissN < 8) gDcHitchMissAddr[gDcHitchMissN] = addr | ((u32)fmt << 29) | (dirtyNode ? 0x10000000u : 0);
        gDcHitchMissN++;
    }
#endif
    sDbgTexMiss++;
    sDbgTexMissTexels += width * height;
    PROF_BEGIN(sPF_TexUpload);
#ifdef DC_HITCH_LOG
    uint64_t _texT0 = timer_ns_gettime64();
#endif

    u32 padded_w = next_pot(width);
    u32 padded_h = next_pot(height);

    if (padded_w < 8)
        padded_w = 8;
    if (padded_h < 8)
        padded_h = 8;
    if (padded_w > 256)
        padded_w = 256;
    if (padded_h > 256)
        padded_h = 256;

    /* The key is the address alone, but after a DMA the RAM there can hold a texture of
       another size (a new scene's or object's). Reusing the old VRAM block in place then
       wrote past its end, over the next block's header in KOS's VRAM heap: allocations
       failed later and the texture-cache wipe that follows hung the game (seen on Odolwa's
       title card after a few scene changes). Give a block of the wrong size back instead. */
    if (dirtyNode && !dirtyNode->pad[0] && dirtyNode->id &&
        (dirtyNode->pow2Info.padded_w != padded_w || dirtyNode->pow2Info.padded_h != padded_h)) {
#ifdef DC_WIPE_TRACE
        {
            static u32 sResizeLog;
            if (sResizeLog < 40) {
                sResizeLog++;
                printf("TEXRESIZE %08X %ux%u -> %ux%u\n", (unsigned)phys_addr, (unsigned)dirtyNode->pow2Info.padded_w,
                       (unsigned)dirtyNode->pow2Info.padded_h, (unsigned)padded_w, (unsigned)padded_h);
            }
        }
#endif
        pvr_mem_free(dirtyNode->id);
        dirtyNode->id = 0;
    }

    float u_scale = (float)width / (float)padded_w;
    float v_scale = (float)height / (float)padded_h;

    size_t tex_bytes;
    if (siz == G_IM_SIZ_4b)
        tex_bytes = (width * height + 1) / 2;
    else if (siz == G_IM_SIZ_8b)
        tex_bytes = width * height;
    else if (siz == G_IM_SIZ_16b)
        tex_bytes = width * height * 2;
    else
        tex_bytes = width * height * 4;

    if (padded_w * padded_h > TEXBUF_TEXELS) {
        PROF_END(sPF_TexUpload);
        PROF_END(sPF_Tex);
        if (newSlot) {
            sTextureCache.pool_pos--;
        } else if ((*node)->id && !(*node)->pad[0]) {
            pvr_mem_free((*node)->id); /* unlinked below: nothing would free it before a wipe */
            (*node)->id = 0;
        }
        *node = (*node)->next; /* unlink this entry only, not the rest of the bucket */
        return (TextureCacheEntry*)NULL;
    }

    GlyphTex* glyph = NULL;
    TexHandle id;

    if (fmt != G_IM_FMT_CI && sGetTexRecolor == 0 && tex_bytes <= GLYPH_MAX_BYTES &&
        (src_stride == 0 || src_stride == width)) {
        u32 dims = (fmt << 28) | (siz << 24) | (width << 12) | height;
        glyph = glyph_find(glyph_hash(src_data, tex_bytes), dims, 1);
        if (glyph != NULL && glyph->id) {
            /* Seen these bytes before: point the entry at the shared copy. */
            if (dirtyNode && !dirtyNode->pad[0] && dirtyNode->id) {
                pvr_mem_free(dirtyNode->id);
            }
            id = glyph->id;
            (*node)->pad[0] = 1;
            sDbgTexMiss--; /* not an upload */
            sDbgTexMissTexels -= width * height;
            goto texture_ready;
        }
    }

    u16* tex_data = sTexDataBuf;
    u8* swapped = sSwapBuf;
    // dont do this memcpy shit
    // only problem is... you'd have to modify whatever creates the assets
    // and DONT OUTPUT AS U64
    if (src_stride != 0 && src_stride != width) {
        /* Tile is a sub-rectangle of a bigger image: pull out its rows. */
        u32 bits = (siz == G_IM_SIZ_4b) ? 4u : (siz == G_IM_SIZ_8b) ? 8u
                 : (siz == G_IM_SIZ_16b) ? 16u : 32u;
        u32 row_bytes    = (width * bits + 7u) / 8u;
        u32 stride_bytes = (src_stride * bits + 7u) / 8u;
        unswizzle_strided_be64(swapped, src_data, row_bytes, stride_bytes, height);
    } else {
        memcpy(swapped, src_data, tex_bytes);
        swap_bytes_64(swapped, tex_bytes);
    }

    convert_texels(swapped, tex_data, fmt, siz, palette, width * height);

#ifdef DC_BOOT_TRACE
    {
        u32 nz = 0, k, cnt = width * height;
        u32 pf = pvr_tex_fmt_for(fmt, siz);

        for (k = 0; k < cnt; k++) {
            u16 t = tex_data[k];
            nz |= (pf == PVR_TXRFMT_ARGB4444) ? (t & 0x0FFF) : (t & 0x7FFF);
        }
        if (nz == 0) {
            static u32 sBlackTexLogged;

            if (sBlackTexLogged++ < 40) {
                printf("BLACKTEX addr %08X (seg %08X) fmt %u siz %u %ux%u line %u pal %u first %02X%02X%02X%02X\n",
                       (unsigned)addr, (unsigned)sCurTexAddr, (unsigned)fmt, (unsigned)siz, (unsigned)width,
                       (unsigned)height, (unsigned)line, (unsigned)palette, swapped[0], swapped[1], swapped[2], swapped[3]);
            }
        }
    }
#endif
    if (sGetTexRecolor) recolor_texels(tex_data, (u32)(width * height), pvr_tex_fmt_for(fmt, siz));
    vismono_bake_texels(tex_data, (u32)(width * height), pvr_tex_fmt_for(fmt, siz));

    if (width != padded_w || height != padded_h)
        pad_texture_to_pow2(tex_data, width, height, padded_w, padded_h);
#ifdef DC_HITCH_LOG
    uint64_t _texT1 = timer_ns_gettime64();
    gDcTexConvNs += _texT1 - _texT0;
#endif

    if (glyph != NULL) {
        /* New small texture: give it its own VRAM, owned by the glyph table. */
        pvr_ptr_t pvr_tex = pvr_mem_malloc(padded_w * padded_h * 2);

        if (pvr_tex) {
            dc_txr_load16(tex_data, pvr_tex, padded_w, padded_h);
            if (dirtyNode && !dirtyNode->pad[0] && dirtyNode->id) {
                pvr_mem_free(dirtyNode->id);
            }
            glyph->id = pvr_tex;
            id = pvr_tex;
            (*node)->pad[0] = 1;
#ifdef DC_HITCH_LOG
            gDcTexLoadNs += timer_ns_gettime64() - _texT1;
#endif
            goto texture_ready;
        }
        if (sOomLogged < 64) { sOomLogged++; printf("PVROOM: glyph %ux%u alloc failed (vram free %u)\n", (unsigned)padded_w, (unsigned)padded_h, (unsigned)pvr_mem_available()); }
        glyph->hash = 0; /* no VRAM: drop the reservation, use the normal path */
        sGlyphCount--;
    }

    if (dirtyNode && dirtyNode->pad[0]) {
        /* The entry pointed at a shared glyph texture: don't overwrite it in place. */
        dirtyNode = NULL;
    }

    if (dirtyNode && dirtyNode->id) {
        /* Reuse the dirty entry's PVR VRAM: same padded size (checked above). */
        id = dirtyNode->id;
        dc_txr_load16(tex_data, (pvr_ptr_t)id, padded_w, padded_h);
    } else {
        pvr_ptr_t pvr_tex = pvr_mem_malloc(padded_w * padded_h * 2);
        if (!pvr_tex) {
            pvrOOM = 1;
            if (sOomLogged < 64) { sOomLogged++; printf("PVROOM: tex upload alloc %u B failed\n", (unsigned)(padded_w * padded_h * 2)); }
            PROF_END(sPF_TexUpload);
            PROF_END(sPF_Tex);
            if (newSlot) {
                sTextureCache.pool_pos--;
            }
            *node = (*node)->next; /* unlink this entry only, not the rest of the bucket */
            return NULL;
        }
        dc_txr_load16(tex_data, pvr_tex, padded_w, padded_h);
        id = pvr_tex;
    }
    (*node)->pad[0] = 0;
#ifdef DC_HITCH_LOG
    gDcTexLoadNs += timer_ns_gettime64() - _texT1;
#endif

texture_ready:
    (*node)->key = newkey;
    (*node)->addr = phys_addr;
    (*node)->fmt = fmt;
    (*node)->siz = siz;
    (*node)->width = width;
    (*node)->height = height;
    (*node)->line = line;
    (*node)->palette = palette;
    (*node)->tlutType = sTlutType;
    (*node)->tlutVersion = ((fmt == G_IM_FMT_CI) ? sTlutChecksum : 0) ^ sGetTexRecolor ^ VISMONO_TEX_SALT; /* + recolour key */
    (*node)->id = id;
    (*node)->dirty = 0;
    (*node)->pad[1] = 0; /* flip bits baked into the texels: product textures only */

    (*node)->pow2Info.u_scale = u_scale;
    (*node)->pow2Info.v_scale = v_scale;
    (*node)->pow2Info.padded_w = padded_w;
    (*node)->pow2Info.padded_h = padded_h;

    sLastTexAddr = phys_addr;
    sLastTexFmt = fmt;
    sLastTexSiz = siz;
    sLastTexWidth = width;
    sLastTexHeight = height;
    sLastTexLine = line;
    sLastTexPalette = palette;
    sLastTexResult = id;

    PROF_END(sPF_TexUpload);
    PROF_END(sPF_Tex);
    return (*node);
}

static void mtx_identity(float m[4][4]) {
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            m[i][j] = (i == j) ? 1.0f : 0.0f;
}

static void mtx_mul(float res[4][4], const float a[4][4], const float b[4][4]) {
    // Row-major A*B via SH4 XMTRX: load B^T, apply A^T => B^T * A^T = (AB)^T => row-major AB
    /* `a` is the display list's matrix, which the game may place on a 4-byte boundary (MM
       does: a G_MTX at 0x8C4D2A44 in the gfx pool). The aligned path uses 64-bit FPU loads,
       an address error on real hardware that Flycast does not raise. */
    if (((((uintptr_t)res) | ((uintptr_t)a) | ((uintptr_t)b)) & 7) == 0) {
        shz_xmtrx_load_apply_store_4x4((float*)res, (const float*)b, (const float*)a);
    } else {
        shz_xmtrx_load_apply_store_unaligned_4x4((float*)res, (const float*)b, (const float*)a);
    }
}

static void rsp_reset(void) {
    rsp.modelview_stack_size = 1;
    mtx_identity(rsp.modelview_stack[0]);
    mtx_identity(rsp.P_matrix);
    mtx_identity(rsp.MP_matrix);
    sGeometryMode = 0;
    sGeometryDirty = 0;
    sNumLights = 0;
    sAmbient.r = 0.2f;
    sAmbient.g = 0.2f;
    sAmbient.b = 0.2f;
    memset(sLights, 0, sizeof(sLights));
    sLookAtX[0] = 1.0f; sLookAtX[1] = 0.0f; sLookAtX[2] = 0.0f;
    sLookAtY[0] = 0.0f; sLookAtY[1] = 1.0f; sLookAtY[2] = 0.0f;
    sLookAtValid = 0;
    sViewportScaleX = 160.0f;
    sViewportScaleY = 120.0f;
    sViewportTransX = 160.0f;
    sViewportTransY = 120.0f;

    // Texture scale defaults to 1.0
    rsp.texture_scale_s = 1.0f;
    rsp.texture_scale_t = 1.0f;

    // Initialize combiner state to pass through shade color
    memset(&sCombinerState, 0, sizeof(sCombinerState));
    sCombinerState.d0 = 4;
    sCombinerState.d1 = 0;
    sCombineValid = 0; /* sCombineMode no longer describes sCombinerState: the next SETCOMBINE parses */
    sEmitCacheDirty = 1;
    sCombCacheDirty = 1;
    sCcVer++;
    sTexRecolor = 0; /* the reset combiner is not a recolour combiner */
    // Reset depth state
    sDepthTestEnabled = 1;
    sDepthWriteEnabled = 1;

    // Reset blend state
    sBlendingEnabled = 0;

    // Reset alpha test state
    sAlphaTestEnabled = 0;
    sFogChanged = 0;
    sFogColChanged = 0;
    /* Safety: clear the damage-flash redirect each frame so a dropped end-bracket
       can't leak the tint into the next frame's geometry. */
    sDamageFlash = 0;
    sDamageCapture = 0;

    sDrawingSkybox = 0;

    sPvrColDirty = 1;
    sPvrTexDirty = 1;
    sPvrHdrTexId = 0;

    sDoAdd = 0;

    // Reset other mode registers
    sOtherModeL = Z_CMP | Z_UPD;
    sOtherModeH = 0;
    sOmlApplied = 0; /* the derived fog/offset state was not recomputed: the next SETOTHERMODE_L applies */
}

static void recalc_MP(void) {
    mtx_mul(rsp.MP_matrix, rsp.modelview_stack[rsp.modelview_stack_size - 1], rsp.P_matrix);
    sMatrixDirty = 1;
    sLightMtxDirty = 1;   /* light dirs are transformed by the modelview top */
}
#define recip127 0.00787402f
// ============================================================================
// LIGHTING
// ============================================================================
/* Build sCoeffMtx: each column i = (M^T * worldDir_i) * recip127, where M is the
   modelview-top upper-3x3. Dotting a RAW s8 normal against column i then equals
   normalize(M*n) . worldDir_i (the current per-vertex result) without any
   per-vertex normalize -- the basis of the SF64-style fast path. */
/* Object-space direction of a world-space (post-modelview) direction d, scaled by
   recip127 so a dot with the RAW s8 normal gives cos; the normalize divides out
   the matrix scale.
   Convention check: positions go clip_i = sum_k v_k * M[k][i] (row vector times
   matrix, translation in row 3), so a world normal is n_w = n * R. Then
   n_w . d = n . (R d), and (R d)_k = sum_i R[k][i] d_i = ROW k of R dotted with d.
   This used the COLUMNS (R^T d = R^-1 d for a rotation): the light was rotated
   the opposite way to the model. Rooms (identity model matrix) and light from
   straight above were unaffected, which is why it survived; any yawed actor had
   its horizontal light azimuth mirrored -- Link's back lit from the front with
   the doorway behind the camera (HW side-by-side 2026-09-09). The lookat
   vectors for texgen go through here too, so env maps were mirrored the same
   way (the "lookat swap" noted against SF64). */
static inline void obj_dir(const float* mv, const float* d, float* ox, float* oy, float* oz) {
    float x = mv[0]*d[0] + mv[1]*d[1] + mv[2]*d[2];
    float y = mv[4]*d[0] + mv[5]*d[1] + mv[6]*d[2];
    float z = mv[8]*d[0] + mv[9]*d[1] + mv[10]*d[2];
    float len2 = x*x + y*y + z*z;
    float t = (len2 > 1e-12f) ? (recip127 / sqrtf(len2)) : 0.0f;
    *ox = x*t; *oy = y*t; *oz = z*t;
}
static void build_light_matrices(void) {
    const float* mv = (const float*)rsp.modelview_stack[rsp.modelview_stack_size - 1];
    int n = sNumLights < 3 ? sNumLights : 3;

    /* COEFF: column i = obj-space dir of light i (FTRV(normal)_i = cos_i). */
    for (int i = 0; i < 3; i++) {
        if (i < n)
            obj_dir(mv, sLights[i].dir, &sCoeffMtx[0][i], &sCoeffMtx[1][i], &sCoeffMtx[2][i]);
        else
            sCoeffMtx[0][i] = sCoeffMtx[1][i] = sCoeffMtx[2][i] = 0.0f;
    }

    /* COLOR: rows 0..2 = light0/1/2 RGB, row 3 = ambient RGB; col 3 unused.
       FTRV((i0,i1,i2,1)) = (R,G,B,_). */
    for (int i = 0; i < 3; i++) {
        sColorMtx[i][0] = (i < n) ? sLights[i].r : 0.0f;
        sColorMtx[i][1] = (i < n) ? sLights[i].g : 0.0f;
        sColorMtx[i][2] = (i < n) ? sLights[i].b : 0.0f;
        sColorMtx[i][3] = 0.0f;
    }
    sColorMtx[3][0] = sAmbient.r; sColorMtx[3][1] = sAmbient.g;
    sColorMtx[3][2] = sAmbient.b; sColorMtx[3][3] = 0.0f;

    /* ENV (texgen): col 0 = obj lookat Y, col 1 = obj lookat X. */
    obj_dir(mv, sLookAtY, &sEnvMtx[0][0], &sEnvMtx[1][0], &sEnvMtx[2][0]);
    obj_dir(mv, sLookAtX, &sEnvMtx[0][1], &sEnvMtx[1][1], &sEnvMtx[2][1]);
    sEnvMtx[0][2] = sEnvMtx[1][2] = sEnvMtx[2][2] = 0.0f;

    /* BATCH 2 (only when >3 directionals): lights 3..6, no ambient.
       COEFF2 col j = obj-space dir of light 3+j (FTRV(normal,w=0) lane j = cos);
       row 3 = 0 so the normal's w lane never contributes.
       COLOR2 row j = light 3+j RGB; FTRV((i3,i4,i5,i6)) = (R,G,B,_). */
    if (sNumLights > 3) {
        int n2 = sNumLights - 3;
        if (n2 > 4) n2 = 4;
        for (int j = 0; j < 4; j++) {
            if (j < n2)
                obj_dir(mv, sLights[3 + j].dir, &sCoeffMtx2[0][j], &sCoeffMtx2[1][j], &sCoeffMtx2[2][j]);
            else
                sCoeffMtx2[0][j] = sCoeffMtx2[1][j] = sCoeffMtx2[2][j] = 0.0f;
            sCoeffMtx2[3][j] = 0.0f;

            sColorMtx2[j][0] = (j < n2) ? sLights[3 + j].r : 0.0f;
            sColorMtx2[j][1] = (j < n2) ? sLights[3 + j].g : 0.0f;
            sColorMtx2[j][2] = (j < n2) ? sLights[3 + j].b : 0.0f;
            sColorMtx2[j][3] = 0.0f;
        }
    }

    sLightMtxDirty = 0;
}
// Extended lighting: also outputs transformed normal for texture gen
// ============================================================================
// COLOR COMBINER
// ============================================================================
static void parse_combiner(void) {
    PROF_BEGIN(sPF_Combiner);
    u32 w0 = (u32)(sCombineMode >> 32);
    u32 w1 = (u32)(sCombineMode & 0xFFFFFFFF);

    sCombinerState.a0 = (w0 >> 20) & 0xF;
    sCombinerState.b0 = (w1 >> 28) & 0xF;
    sCombinerState.c0 = (w0 >> 15) & 0x1F;
    sCombinerState.d0 = (w1 >> 15) & 0x7;

    sCombinerState.a1 = (w0 >> 5) & 0xF;
    sCombinerState.b1 = (w1 >> 24) & 0xF;
    sCombinerState.c1 = (w0 >> 0) & 0x1F;
    sCombinerState.d1 = (w1 >> 6) & 0x7;

    sCombinerState.uses_texture =
        (sCombinerState.a0 == 1 || sCombinerState.a0 == 2 || sCombinerState.b0 == 1 || sCombinerState.b0 == 2 ||
         sCombinerState.c0 == 1 || sCombinerState.c0 == 2 || sCombinerState.c0 == 8 || sCombinerState.c0 == 9 ||
         sCombinerState.d0 == 1 || sCombinerState.d0 == 2 || sCombinerState.a1 == 1 || sCombinerState.a1 == 2 ||
         sCombinerState.b1 == 1 || sCombinerState.b1 == 2 || sCombinerState.c1 == 1 || sCombinerState.c1 == 2 ||
         sCombinerState.c1 == 8 || sCombinerState.c1 == 9 || sCombinerState.d1 == 1 || sCombinerState.d1 == 2);

    /* Shade = MUX 4 for 4-bit (a,b,d), MUX 4 or 11 (shade_alpha) for 5-bit (c) */
    sCombinerState.uses_shade =
        (sCombinerState.a0 == 4 || sCombinerState.b0 == 4 || sCombinerState.d0 == 4 ||
         sCombinerState.c0 == 4 || sCombinerState.c0 == 11 ||
         sCombinerState.a1 == 4 || sCombinerState.b1 == 4 || sCombinerState.d1 == 4 ||
         sCombinerState.c1 == 4 || sCombinerState.c1 == 11);

    /* Alpha MUX fields — separate from color mux.
       N64 combiner alpha inputs: 0=COMBINED,1=TEXEL0,2=TEXEL1,3=PRIM,4=SHADE,5=ENV,6=1,7=0
       Bit positions from GBI macros:
       w0: Aa0=[14:12] Ac0=[11:9]
       w1: Ab0=[14:12] Ad0=[11:9] Aa1=[23:21] Ac1=[20:18] Ab1=[5:3] Ad1=[2:0] */
    sCombinerState.aa0 = (w0 >> 12) & 0x7;
    sCombinerState.ac0 = (w0 >> 9) & 0x7;
    sCombinerState.ab0 = (w1 >> 12) & 0x7;
    sCombinerState.ad0 = (w1 >> 9) & 0x7;
    sCombinerState.aa1 = (w1 >> 21) & 0x7;
    sCombinerState.ac1 = (w1 >> 18) & 0x7;
    sCombinerState.ab1 = (w1 >> 3) & 0x7;
    sCombinerState.ad1 = w1 & 0x7;
    sCombinerState.alpha_uses_texture =
        (sCombinerState.aa0 == 1 || sCombinerState.aa0 == 2 ||
         sCombinerState.ab0 == 1 || sCombinerState.ab0 == 2 ||
         sCombinerState.ac0 == 1 || sCombinerState.ac0 == 2 ||
         sCombinerState.ad0 == 1 || sCombinerState.ad0 == 2 ||
         sCombinerState.aa1 == 1 || sCombinerState.aa1 == 2 ||
         sCombinerState.ab1 == 1 || sCombinerState.ab1 == 2 ||
         sCombinerState.ac1 == 1 || sCombinerState.ac1 == 2 ||
         sCombinerState.ad1 == 1 || sCombinerState.ad1 == 2);

    sCombinerState.uses_shade = sCombinerState.uses_shade ||
        (sCombinerState.aa0 == 4 || sCombinerState.ab0 == 4 ||
         sCombinerState.ac0 == 4 || sCombinerState.ad0 == 4 ||
         sCombinerState.aa1 == 4 || sCombinerState.ab1 == 4 ||
         sCombinerState.ac1 == 4 || sCombinerState.ad1 == 4);

    /* Multi-texture: combiner references TEXEL1 (mux value 2) or
       TEXEL1_ALPHA (5-bit mux value 9) */
    sMultiTexEnabled =
        (sCombinerState.a0 == 2 || sCombinerState.b0 == 2 || sCombinerState.d0 == 2 ||
         sCombinerState.c0 == 2 || sCombinerState.c0 == 9 ||
         sCombinerState.a1 == 2 || sCombinerState.b1 == 2 || sCombinerState.d1 == 2 ||
         sCombinerState.c1 == 2 || sCombinerState.c1 == 9);

    PROF_END(sPF_Combiner);
}

// Lookup table for 4-bit inputs (a, b, d)
static inline void get_cc_input_4bit(int mux, float* shade, float* combined, float* out) {
    switch (mux) {
        case 0:
            out[0] = combined[0];
            out[1] = combined[1];
            out[2] = combined[2];
            out[3] = combined[3];
            break;
        case 1: // TEXEL0
            out[0] = out[1] = out[2] = out[3] = sTexSubst0;
            break;
        case 2: // TEXEL1
            out[0] = out[1] = out[2] = out[3] = sTexSubst1;
            break;
        case 3:
            out[0] = sPrimColor[0];
            out[1] = sPrimColor[1];
            out[2] = sPrimColor[2];
            out[3] = sPrimColor[3];
            break;
        case 4:
            out[0] = shade[0];
            out[1] = shade[1];
            out[2] = shade[2];
            out[3] = shade[3];
            break;
        case 5:
            out[0] = sEnvColor[0];
            out[1] = sEnvColor[1];
            out[2] = sEnvColor[2];
            out[3] = sEnvColor[3];
            break;
        case 6:
            out[0] = out[1] = out[2] = out[3] = 1.0f;
            break;
        default:
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            break;
    }
}

// Lookup table for 5-bit inputs (c only - has more options)
static inline void get_cc_input_5bit(int mux, float* shade, float* combined, float* out) {
    switch (mux) {
        case 0:
            out[0] = combined[0];
            out[1] = combined[1];
            out[2] = combined[2];
            out[3] = combined[3];
            break;
        case 1: // TEXEL0
            out[0] = out[1] = out[2] = out[3] = sTexSubst0;
            break;
        case 2: // TEXEL1
            out[0] = out[1] = out[2] = out[3] = sTexSubst1;
            break; /* fell through to PRIMITIVE: TEXEL1 as the multiplier read the prim colour */
        case 3:
            out[0] = sPrimColor[0];
            out[1] = sPrimColor[1];
            out[2] = sPrimColor[2];
            out[3] = sPrimColor[3];
            break;
        case 4:
            out[0] = shade[0];
            out[1] = shade[1];
            out[2] = shade[2];
            out[3] = shade[3];
            break;
        case 5:
            out[0] = sEnvColor[0];
            out[1] = sEnvColor[1];
            out[2] = sEnvColor[2];
            out[3] = sEnvColor[3];
            break;
        case 6:
            out[0] = out[1] = out[2] = out[3] = 1.0f;
            break;
        case 8: // TEXEL0_ALPHA
            out[0] = out[1] = out[2] = out[3] = sTexSubst0;
            break;
        case 9: // TEXEL1_ALPHA
            out[0] = out[1] = out[2] = out[3] = sTexSubst1;
            break;
        case 10:
            out[0] = out[1] = out[2] = out[3] = sPrimColor[3];
            break;
        case 11:
            out[0] = out[1] = out[2] = out[3] = shade[3];
            break;
        case 12:
            out[0] = out[1] = out[2] = out[3] = sEnvColor[3];
            break;
        case 13: // LOD_FRACTION (treat as prim_lod_frac for now)
        case 14: // PRIM_LOD_FRAC — from gDPSetPrimColor lodfrac
            out[0] = out[1] = out[2] = out[3] = sPrimLodFrac;
            break;
        default:
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            break;
    }
}

/* Alpha mux lookup (3-bit): 0=COMBINED,1=TEX0,2=TEX1,3=PRIM,4=SHADE,5=ENV,6=1,7=0 */
static inline float get_alpha_abd(int mux, float shade_a, float combined_a) {
    switch (mux) {
        case 0: return combined_a;
        case 1: return sTexSubst0;  /* TEXEL0 */
        case 2: return sTexSubst1;  /* TEXEL1 */
        case 3: return sPrimColor[3];
        case 4: return shade_a;
        case 5: return sEnvColor[3];
        case 6: return 1.0f;
        default: return 0.0f;
    }
}
/* Alpha C (multiplier): 0=LOD_FRAC,1=TEX0,2=TEX1,3=PRIM,4=SHADE,5=ENV,6=PRIM_LOD_FRAC,7=0 */
static inline float get_alpha_c(int mux, float shade_a, float combined_a) {
    switch (mux) {
        case 0: return sPrimLodFrac;   /* LOD_FRACTION */
        case 1: return sTexSubst0;  /* TEXEL0 */
        case 2: return sTexSubst1;  /* TEXEL1 */
        case 3: return sPrimColor[3];
        case 4: return shade_a;
        case 5: return sEnvColor[3];
        case 6: return sPrimLodFrac;   /* PRIM_LOD_FRAC */
        default: return 0.0f;
    }
}

static u8 not_jank(u8 index) {
    return index != 6 && index != 7 && index != 15 && index != 31;
}


static void __attribute__((unused)) get_combiner_color_ref(float shade[4], float out[4]) {
    float colA[4], colB[4], colC[4], colD[4];
    float cycle0[4];
    float dummy[4] = { 0, 0, 0, 0 };
//if (shade == global_dummy)
   // printf("a0 %d b0 %d c0 %d d0 %d\n",sCombinerState.a0, sCombinerState.b0,sCombinerState.c0,sCombinerState.d0);

    sDrawingSkybox = (sCombinerState.c0 == G_CCMUX_PRIMITIVE_ALPHA);

/*     if ((sCombinerState.a0 == G_CCMUX_K5) && (G_CCMUX_K5) && (sCombinerState.c0 == G_CCMUX_0) &&
    (sCombinerState.a1 == G_CCMUX_K5) && (sCombinerState.b1 == G_CCMUX_K5) && (sCombinerState.c1 == G_CCMUX_0) &&
    (sCombinerState.d0 == G_CCMUX_PRIMITIVE) && (sCombinerState.d1 == G_CCMUX_PRIMITIVE)) {

            out[0] = 0;
            out[1] = 0;
            out[2] = 0;
            out[3] = sPrimColor[3];
        if (!sDoAdd) {
            sPvrColDirty = 1;
            sPvrTexDirty = 1;
            sPvrNeedHeader = 1;
        }
//        printf("doing lens flare maybe\n");
                    sDoAdd = 3;
        } else */ {
    /* Cycle 0 — color (RGB) */
    get_cc_input_4bit(sCombinerState.a0, shade, dummy, colA);
    get_cc_input_4bit(sCombinerState.b0, shade, dummy, colB);
    get_cc_input_5bit(sCombinerState.c0, shade, dummy, colC);
    get_cc_input_4bit(sCombinerState.d0, shade, dummy, colD);

#if 1
    if (sRecolorActive && sRecolorMode != 3) {
        if (sDoAdd) { sPvrColDirty = 1; sPvrTexDirty = 1; sPvrNeedHeader = 1; }
        sDoAdd = 0;
    } else if (sCombinerState.d1 == G_CCMUX_ENVIRONMENT) {
//        sDrawingSkybox = 0;
        if (!sDoAdd) {
            sPvrColDirty = 1;
            sPvrTexDirty = 1;
            sPvrNeedHeader = 1;
        }
        sDoAdd = 2;
    } else if (sCombinerState.d0 == G_CCMUX_ENVIRONMENT) {
  //      sDrawingSkybox = 0;
        if (!sDoAdd) {
            sPvrColDirty = 1;
            sPvrTexDirty = 1;
            sPvrNeedHeader = 1;
        }
        sDoAdd = 1;
    } /* else if (not_jank(sCombinerState.a1) && not_jank(sCombinerState.b1) && not_jank(sCombinerState.c1) && sCombinerState.d1 == G_CCMUX_PRIMITIVE) {
        sDrawingSkybox = 0;
        if (!sDoAdd) {
            sPvrColDirty = 1;
            sPvrTexDirty = 1;
            sPvrNeedHeader = 1;
        }
        sDoAdd = 6;
    } else if (not_jank(sCombinerState.a0) && not_jank(sCombinerState.b0) && not_jank(sCombinerState.c0) && sCombinerState.d0 == G_CCMUX_PRIMITIVE) {
        sDrawingSkybox = 0;
        if (!sDoAdd) {
            sPvrColDirty = 1;
            sPvrTexDirty = 1;
            sPvrNeedHeader = 1;
        }
        sDoAdd = 3;
    } */ else {
        if (sDoAdd) {
            sPvrColDirty = 1;
            sPvrTexDirty = 1;
            sPvrNeedHeader = 1;
        }
        sDoAdd = 0;
    }
#endif
    for (int i = 0; i < 3; i++) {
        cycle0[i] = (colA[i] - colB[i]) * colC[i];
        if (sDoAdd != 1 && sDoAdd != 3) {
            cycle0[i] += colD[i];
        } 
        if (cycle0[i] < 0.0f) cycle0[i] = 0.0f;
        if (cycle0[i] > 1.0f) cycle0[i] = 1.0f;
    }
    /* Cycle 0 — alpha (separate mux) */
    {
        float aA = get_alpha_abd(sCombinerState.aa0, shade[3], 0.0f);
        float aB = get_alpha_abd(sCombinerState.ab0, shade[3], 0.0f);
        float aC = get_alpha_c(sCombinerState.ac0, shade[3], 0.0f);
        float aD = get_alpha_abd(sCombinerState.ad0, shade[3], 0.0f);
        cycle0[3] = (aA - aB) * aC + aD;
        if (cycle0[3] < 0.0f) cycle0[3] = 0.0f;
        if (cycle0[3] > 1.0f) cycle0[3] = 1.0f;
    }
    if (sRecolorActive && sRecolorMode == 1) cycle0[0] = cycle0[1] = cycle0[2] = 1.0f;

    /* Cycle 1 — color (RGB) */
    get_cc_input_4bit(sCombinerState.a1, shade, cycle0, colA);
    get_cc_input_4bit(sCombinerState.b1, shade, cycle0, colB);
    get_cc_input_5bit(sCombinerState.c1, shade, cycle0, colC);
    get_cc_input_4bit(sCombinerState.d1, shade, cycle0, colD);

    sShadeAdd = !sDoAdd && !(sRecolorActive && sRecolorMode != 3) && sCombinerState.d1 == G_CCMUX_SHADE &&
                sCombinerState.uses_texture;
    for (int i = 0; i < 3; i++) {
        out[i] = (colA[i] - colB[i]) * colC[i];
        if (sDoAdd != 2 && sDoAdd != 6 && !sShadeAdd)
            out[i] += colD[i];
        if (out[i] < 0.0f) out[i] = 0.0f;
        if (out[i] > 1.0f) out[i] = 1.0f;
    }
    /* Cycle 1 — alpha (separate mux) */
    {
        float aA = get_alpha_abd(sCombinerState.aa1, shade[3], cycle0[3]);
        float aB = get_alpha_abd(sCombinerState.ab1, shade[3], cycle0[3]);
        float aC = get_alpha_c(sCombinerState.ac1, shade[3], cycle0[3]);
        float aD = get_alpha_abd(sCombinerState.ad1, shade[3], cycle0[3]);
        out[3] = (aA - aB) * aC + aD;
        if (out[3] < 0.0f) out[3] = 0.0f;
        if (out[3] > 1.0f) out[3] = 1.0f;
    }
    if (sRecolorActive && sRecolorMode == 2) out[0] = out[1] = out[2] = 1.0f;
}
}
/* get_combiner_color, compiled: each input of the two cycles is resolved once per combiner
   state (combine mode, prim/env colour, LOD fraction, texel stand-ins; sCcVer) to a constant,
   the vertex colour, its alpha, or cycle 0's result, so a vertex costs a few multiply-adds
   instead of eight mux switches (9% of the game thread on hardware). Results and side
   effects match get_combiner_color_ref; -DDC_COMBINER_CHECK compares every call. */
/* The plan's structure (which inputs are constants, shade, its alpha or cycle 0) depends
   only on the combine mode and is rebuilt when sCcVer changes. The constants' values are
   copied from their sources (prim/env colour, LOD fraction, texel stand-ins) when
   sCcColorVer changes, which happens before almost every actor draw: a copy per input,
   no mux decoding. Evaluation then reads plain values. */
enum { CC_CONST, CC_SHADE, CC_SHADE_A, CC_COMB };
typedef struct { u8 kind, scalar; const float* p; float v[4]; } CcIn;
typedef struct { u8 kind; const float* p; float v; } CcInA;
static struct { u32 ver, cver; CcIn c0[4], c1[4]; CcInA a0[4], a1[4]; } sCcPlan;
static u32 sCcColorVer = 1;
static const float sCcZero[4] = { 0, 0, 0, 0 }, sCcOne[4] = { 1, 1, 1, 1 };

static void cc_rgb_in(CcIn* in, int mux, int five, int cycle1) {
    in->kind = CC_CONST;
    in->scalar = 0;
    in->p = sCcZero;
    switch (mux) {
        case 0: if (cycle1) in->kind = CC_COMB; break; /* COMBINED: cycle 0 sees zeros */
        case 1: in->scalar = 1; in->p = &sTexSubst0; break;
        case 2: in->scalar = 1; in->p = &sTexSubst1; break;
        case 3: in->p = sPrimColor; break;
        case 4: in->kind = CC_SHADE; break;
        case 5: in->p = sEnvColor; break;
        case 6: in->p = sCcOne; break;
        default:
            if (!five) break;
            switch (mux) {
                case 8: in->scalar = 1; in->p = &sTexSubst0; break;
                case 9: in->scalar = 1; in->p = &sTexSubst1; break;
                case 10: in->scalar = 1; in->p = &sPrimColor[3]; break;
                case 11: in->kind = CC_SHADE_A; break;
                case 12: in->scalar = 1; in->p = &sEnvColor[3]; break;
                case 13: case 14: in->scalar = 1; in->p = &sPrimLodFrac; break;
                default: break;
            }
            break;
    }
}

static void cc_alpha_in(CcInA* in, int mux, int isC, int cycle1) {
    in->kind = CC_CONST;
    in->p = sCcZero;
    switch (mux) {
        case 0:
            if (isC) in->p = &sPrimLodFrac;      /* LOD_FRACTION */
            else if (cycle1) in->kind = CC_COMB; /* COMBINED alpha */
            break;
        case 1: in->p = &sTexSubst0; break;
        case 2: in->p = &sTexSubst1; break;
        case 3: in->p = &sPrimColor[3]; break;
        case 4: in->kind = CC_SHADE_A; break;
        case 5: in->p = &sEnvColor[3]; break;
        case 6: in->p = isC ? &sPrimLodFrac : sCcOne; break;
        default: break;
    }
}

static void cc_refresh_consts(void) {
    CcIn* c[8] = { &sCcPlan.c0[0], &sCcPlan.c0[1], &sCcPlan.c0[2], &sCcPlan.c0[3],
                   &sCcPlan.c1[0], &sCcPlan.c1[1], &sCcPlan.c1[2], &sCcPlan.c1[3] };

    for (int k = 0; k < 8; k++) {
        CcIn* in = c[k];

        if (in->scalar) {
            in->v[0] = in->v[1] = in->v[2] = in->v[3] = in->p[0];
        } else {
            in->v[0] = in->p[0];
            in->v[1] = in->p[1];
            in->v[2] = in->p[2];
            in->v[3] = in->p[3];
        }
    }
    for (int k = 0; k < 4; k++) {
        sCcPlan.a0[k].v = sCcPlan.a0[k].p[0];
        sCcPlan.a1[k].v = sCcPlan.a1[k].p[0];
    }
    sCcPlan.cver = sCcColorVer;
}

static void cc_build_plan(void) {
    const int m0[4] = { sCombinerState.a0, sCombinerState.b0, sCombinerState.c0, sCombinerState.d0 };
    const int m1[4] = { sCombinerState.a1, sCombinerState.b1, sCombinerState.c1, sCombinerState.d1 };
    const int x0[4] = { sCombinerState.aa0, sCombinerState.ab0, sCombinerState.ac0, sCombinerState.ad0 };
    const int x1[4] = { sCombinerState.aa1, sCombinerState.ab1, sCombinerState.ac1, sCombinerState.ad1 };

    for (int k = 0; k < 4; k++) {
        cc_rgb_in(&sCcPlan.c0[k], m0[k], k == 2, 0);
        cc_rgb_in(&sCcPlan.c1[k], m1[k], k == 2, 1);
        cc_alpha_in(&sCcPlan.a0[k], x0[k], k == 2, 0);
        cc_alpha_in(&sCcPlan.a1[k], x1[k], k == 2, 1);
    }
    sCcPlan.ver = sCcVer;
    cc_refresh_consts();
}

#define CC_RGB(in, i) ((in).kind == CC_CONST ? (in).v[i] : (in).kind == CC_SHADE ? shade[i] \
                       : (in).kind == CC_SHADE_A ? shade[3] : cycle0[i])
#define CC_A(in) ((in).kind == CC_CONST ? (in).v : (in).kind == CC_SHADE_A ? shade[3] : cycle0[3])

/* The combiner's state side effects (plan, sDrawingSkybox, sDoAdd, sShadeAdd and the header
   dirty flags they raise), without evaluating the colour. walk_dl needs these on every
   combine/prim/env change and vertex load; evaluating all eight channels there was ~10% of
   the renderer for a result nobody read. */
static inline void cc_update_state(void) {
    if (sCcPlan.ver != sCcVer) cc_build_plan();
    else if (sCcPlan.cver != sCcColorVer) cc_refresh_consts();

    /* side effects, as in get_combiner_color_ref */
    sDrawingSkybox = (sCombinerState.c0 == G_CCMUX_PRIMITIVE_ALPHA);
    if (sRecolorActive && sRecolorMode != 3) { /* the colour blend is baked into the texture: no offset colour */
        if (sDoAdd) { sPvrColDirty = 1; sPvrTexDirty = 1; sPvrNeedHeader = 1; }
        sDoAdd = 0;
    } else if (sCombinerState.d1 == G_CCMUX_ENVIRONMENT) {
        if (!sDoAdd) { sPvrColDirty = 1; sPvrTexDirty = 1; sPvrNeedHeader = 1; }
        sDoAdd = 2;
    } else if (sCombinerState.d0 == G_CCMUX_ENVIRONMENT) {
        if (!sDoAdd) { sPvrColDirty = 1; sPvrTexDirty = 1; sPvrNeedHeader = 1; }
        sDoAdd = 1;
    } else {
        if (sDoAdd) { sPvrColDirty = 1; sPvrTexDirty = 1; sPvrNeedHeader = 1; }
        sDoAdd = 0;
    }
    {
        const u8 sa = !sDoAdd && !(sRecolorActive && sRecolorMode != 3) && sCombinerState.d1 == G_CCMUX_SHADE &&
                      sCombinerState.uses_texture;

        if (sa != sShadeAdd) { sShadeAdd = sa; sPvrColDirty = 1; sPvrTexDirty = 1; sPvrNeedHeader = 1; }
    }
}

static inline void get_combiner_color(float shade[4], float out[4]) {
    float cycle0[4] = { 0, 0, 0, 0 };

    cc_update_state();
    {
        const int add0 = (sDoAdd != 1 && sDoAdd != 3), add1 = (sDoAdd != 2 && sDoAdd != 6) && !sShadeAdd;
        float t;

        for (int i = 0; i < 3; i++) {
            t = (CC_RGB(sCcPlan.c0[0], i) - CC_RGB(sCcPlan.c0[1], i)) * CC_RGB(sCcPlan.c0[2], i);
            if (add0) t += CC_RGB(sCcPlan.c0[3], i);
            cycle0[i] = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
        }
        t = (CC_A(sCcPlan.a0[0]) - CC_A(sCcPlan.a0[1])) * CC_A(sCcPlan.a0[2]) + CC_A(sCcPlan.a0[3]);
        cycle0[3] = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
        if (sRecolorActive && sRecolorMode == 1) cycle0[0] = cycle0[1] = cycle0[2] = 1.0f; /* lerp is in the texture */

        for (int i = 0; i < 3; i++) {
            t = (CC_RGB(sCcPlan.c1[0], i) - CC_RGB(sCcPlan.c1[1], i)) * CC_RGB(sCcPlan.c1[2], i);
            if (add1) t += CC_RGB(sCcPlan.c1[3], i);
            out[i] = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
        }
        t = (CC_A(sCcPlan.a1[0]) - CC_A(sCcPlan.a1[1])) * CC_A(sCcPlan.a1[2]) + CC_A(sCcPlan.a1[3]);
        out[3] = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
        if (sRecolorActive && sRecolorMode == 2) out[0] = out[1] = out[2] = 1.0f; /* colour is the texture */
    }
#ifdef DC_COMBINER_CHECK
    {
        static u32 sChecks, sBad;
        float ref[4];
        u8 doAdd = sDoAdd;

        get_combiner_color_ref(shade, ref);
        sDoAdd = doAdd;
        sChecks++;
        for (int i = 0; i < 4; i++) {
            if (fabsf(ref[i] - out[i]) > 1e-5f) {
                if (sBad++ < 20) {
                    printf("CCCHECK mismatch ch %d ref %f new %f (a0 %d b0 %d c0 %d d0 %d / %d %d %d %d)\n", i,
                           (double)ref[i], (double)out[i], sCombinerState.a0, sCombinerState.b0, sCombinerState.c0,
                           sCombinerState.d0, sCombinerState.a1, sCombinerState.b1, sCombinerState.c1,
                           sCombinerState.d1);
                }
                break;
            }
        }
        if ((sChecks & 0xFFFFF) == 0) printf("CCCHECK %u calls, %u mismatches\n", (unsigned)sChecks, (unsigned)sBad);
    }
#endif
}

static int combiner_uses_texture(void) {
    return sCombinerState.uses_texture;
}

/* Map N64 geometry-mode cull flags to PVR hardware culling.
   Fast-path screen-space cross: positive = CCW (front), negative = CW (back).
   G_CULL_BACK rejects CW  → PVR_CULLING_CW
   G_CULL_FRONT rejects CCW → PVR_CULLING_CCW */
static inline int pvr_cull_mode(void) {
    int cb = (sGeometryMode & G_CULL_BACK)  != 0;
    int cf = (sGeometryMode & G_CULL_FRONT) != 0;
    if (cb && cf) return PVR_CULLING_SMALL;   
    if (cb)       return PVR_CULLING_CW;
    if (cf)       return PVR_CULLING_CCW;
    return PVR_CULLING_NONE;
}

static int sFogMode = 0;

static void pvr_rebuild_col_header(void) {
    sPvrHdrCol.m0.list_type = sPvrCurrentList;

    sPvrHdrCol.m1.culling = pvr_cull_mode();
    sPvrHdrCol.m1.depth_cmp = (sDepthTestEnabled ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS);
    sPvrHdrCol.m1.depth_write_dis = (!sDepthWriteEnabled);

    /* Untextured PVR vertices have no offset colour, so per-vertex fog has no intensity to
       read: fog is baked into the vertex colour in emit_triangle_fast instead. */
    sPvrHdrCol.m2.fog_type = PVR_FOG_DISABLE;
    sPvrHdrCol.m2.alpha = sPvrCurrentList > PVR_LIST_OP_MOD;

    if (sAlphaTestEnabled || sBlendingEnabled) {
        sPvrHdrCol.m2.blend_src = PVR_BLEND_SRCALPHA;
        sPvrHdrCol.m2.blend_dst = PVR_BLEND_INVSRCALPHA;
    } else {
        sPvrHdrCol.m2.blend_src = PVR_BLEND_ONE;
        sPvrHdrCol.m2.blend_dst = PVR_BLEND_ZERO;
    }
}

static void pvr_rebuild_tex_header(TextureCacheEntry* entry) {
    __builtin_prefetch(&sPvrHdrTex);

    int tw = entry->pow2Info.padded_w;
    int th = entry->pow2Info.padded_h;
    u32 pfmt = pvr_tex_fmt_for(entry->fmt, entry->siz);
    /* Texture wrapping: translate N64 cms/cmt to PVR uv_clamp/uv_flip */
    u32 cms = tile_eff_cm(sTiles[0].cms, sTiles[0].masks, sTiles[0].uls, sTiles[0].lrs) & ~(u32)(entry->pad[1] & 1);
    u32 cmt = tile_eff_cm(sTiles[0].cmt, sTiles[0].maskt, sTiles[0].ult, sTiles[0].lrt) & ~(u32)((entry->pad[1] >> 1) & 1);

    sPvrHdrTex.m0.list_type = sPvrCurrentList;
    /* The offset color (oargb) is shared by the sDoAdd offset color and vertex
       fog; enable it only when one of those is actually in use, else the PVR
       adds a stale oargb and washes the surface. (Raw builder otherwise inherits
       the template's always-on specular bit.) */
    sPvrHdrTex.m0.oargb_en = (sDoAdd || sShadeAdd || (sGeometryMode & G_FOG)) ? 1 : 0;

    u32 mode1 = sPvrHdrTex.mode1 & (~(PVR_TA_PM1_CULLING_MASK | PVR_TA_PM1_DEPTHCMP_MASK | PVR_TA_PM1_DEPTHWRITE_MASK));
    mode1 |= (pvr_cull_mode() << PVR_TA_PM1_CULLING_SHIFT);
    mode1 |= ((sDepthTestEnabled ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS) << PVR_TA_PM1_DEPTHCMP_SHIFT);
    mode1 |= ((!sDepthWriteEnabled )? (PVR_DEPTHWRITE_DISABLE << PVR_TA_PM1_DEPTHWRITE_SHIFT) : 0);
    sPvrHdrTex.mode1 = mode1;

    u32 mode2 = sPvrHdrTex.mode2 & ( 
        ~(PVR_TA_PM2_TXRALPHA_MASK | PVR_TA_PM2_USIZE_MASK | 
            PVR_TA_PM2_VSIZE_MASK | PVR_TA_PM2_UVCLAMP_MASK | 
            PVR_TA_PM2_UVFLIP_MASK | PVR_TA_PM2_FOG_MASK |
            PVR_TA_PM2_FILTER_MASK | PVR_TA_PM2_ALPHA_MASK | 
        PVR_TA_PM2_SRCBLEND_MASK | PVR_TA_PM2_DSTBLEND_MASK
    ));

    mode2 |= ((__builtin_ctz(tw) - 3) << PVR_TA_PM2_USIZE_SHIFT);
    mode2 |= ((__builtin_ctz(th) - 3) << PVR_TA_PM2_VSIZE_SHIFT);
    mode2 |= ((((!!(cms & 2)) << 1) | (!!(cmt & 2))) << PVR_TA_PM2_UVCLAMP_SHIFT);
    mode2 |= ((((!!(cms & 1)) << 1) | (!!(cmt & 1))) << PVR_TA_PM2_UVFLIP_SHIFT);
    mode2 |= ((pvr_tex_filter()) << PVR_TA_PM2_FILTER_SHIFT);
//    mode2 |= ((((sGeometryMode & G_FOG) && !sDoAdd && !sDamageFlash) ? PVR_FOG_VERTEX : PVR_FOG_DISABLE) << PVR_TA_PM2_FOG_SHIFT);
    if (sFogColChanged != 2) {
mode2 |= ((((sGeometryMode & G_FOG) && !sDoAdd && !sDamageFlash) ? PVR_FOG_VERTEX : PVR_FOG_DISABLE) << PVR_TA_PM2_FOG_SHIFT);    
} else if (sFogColChanged == 2) {
    printf("some table fog snuck in this frame\n");
mode2 |= ((((sGeometryMode & G_FOG) && !sDoAdd) ? PVR_FOG_TABLE : PVR_FOG_DISABLE) << PVR_TA_PM2_FOG_SHIFT);
    }

mode2 |= ((sPvrCurrentList > PVR_LIST_OP_MOD) << PVR_TA_PM2_ALPHA_SHIFT);
    if (sAlphaTestEnabled || sBlendingEnabled) {
        mode2 |= (PVR_BLEND_SRCALPHA << PVR_TA_PM2_SRCBLEND_SHIFT);
        /* Steam puff: additive (SRCALPHA/ONE) instead of SRCALPHA/INVSRCALPHA.
           The single I4 texture has black RGB in its transparent texels, so the
           normal over-blend + bilinear filtering bleeds a dark gray fringe (worst
           along the bottom edge). Additive makes dark/transparent texels add ~zero
           → no fringe, and reads brighter. SRCALPHA (not ONE) keeps the per-effect
           alpha fade working. */
        u32 dstBlend = PVR_BLEND_INVSRCALPHA;
        if (pc_resolve_addr(sTiles[0].texAddr) == pc_resolve_addr(gFreezardSteamTex))
            dstBlend = PVR_BLEND_ONE;
        mode2 |= (dstBlend << PVR_TA_PM2_DSTBLEND_SHIFT);
    } else {
        mode2 |= (PVR_BLEND_ONE << PVR_TA_PM2_SRCBLEND_SHIFT);
        mode2 |= (PVR_BLEND_ZERO << PVR_TA_PM2_DSTBLEND_SHIFT);
        mode2 |= (PVR_TXRALPHA_DISABLE << PVR_TA_PM2_TXRALPHA_SHIFT);
    }
    sPvrHdrTex.mode2 = mode2;

    sPvrHdrTex.m3.pixel_mode = (pfmt == PVR_TXRFMT_ARGB1555) ? PVR_PIXEL_MODE_ARGB1555
                             : (pfmt == PVR_TXRFMT_RGB565)   ? PVR_PIXEL_MODE_RGB565
                                                             : PVR_PIXEL_MODE_ARGB4444;
    sPvrHdrTex.m3.txr_base = to_pvr_txr_ptr(entry->id);

    sPvrHdrTexId = entry->id;
}

/* ---- Multi-texture flush: 3-pass dest-alpha stencil ----
   Pass A (alpha clear): DESTCOLOR/ZERO with white+alpha=0 — clears FB alpha
           in the triangle region while preserving existing color.
   Pass B (mask):        Tile 0 with SRCALPHA/INVSRCALPHA — renders mask shape,
           establishes FB alpha from tile 0's alpha.
   Pass C (fire):        Tile 1 with DESTALPHA/ONE — fire added only where
           FB alpha is non-zero (inside the mask shape).
   All three passes sit at the SAME z as the base draw, deliberately. The hardware
   keeps submission order for equal-z translucent polys (Poe souls have relied on
   that since June). Staggering them nearer was tried 2026-09-11 and reverted: a
   billboard cut by the translucent water plane then had a band of pixels where
   the water sorted BETWEEN the passes, so the additive detail pass painted noise
   onto the water surface along the intersection (fishing pond dust clouds). */
static void flush_multitex_pass2(void) {
    if (sMultiTexVertCount == 0) return;
    int cx1 = -1, cy1 = -1, cx2 = -1, cy2 = -1;   /* user clip currently submitted on this list */

    /* Finalize last batch count */
    if (sMultiTexBatchCount > 0) {
        MtxBatch* last = &sMultiTexBatches[sMultiTexBatchCount - 1];
        last->count = sMultiTexVertCount - last->start;
    }
    if (sMtxCut > 0)
        for (int b = 0; b < sMultiTexBatchCount; b++)
            defer_apply_cut(&sMultiTexBatches[b].start, &sMultiTexBatches[b].count, sMtxCut);

    for (int b = 0; b < sMultiTexBatchCount; b++) {
        MtxBatch* batch = &sMultiTexBatches[b];
        if (batch->count < 3) continue;
        /* Re-assert the scissor the batch was captured under (see flush_pt_buffer). */
        if (batch->sx1 != cx1 || batch->sy1 != cy1 || batch->sx2 != cx2 || batch->sy2 != cy2) {
            cx1 = batch->sx1; cy1 = batch->sy1; cx2 = batch->sx2; cy2 = batch->sy2;
            pvr_submit_user_clip(cx1, cy1, cx2, cy2);
        }

        /* Non-stencil path: simple lerp (ground detail, skybox, water) */
        if (!batch->needs_stencil) {
            u32 bfmt = pvr_tex_fmt_for(batch->texID->fmt, batch->texID->siz);
            pvr_poly_cxt_t cxt;
            pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY,
                              bfmt,// | PVR_TXRFMT_NONTWIDDLED,
                              batch->padW, batch->padH,
                              batch->texID->id, pvr_tex_filter());
            cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
            { int uvc = 0, uvf = 0;
              if (batch->cms & 2) uvc |= PVR_UVCLAMP_U;
              if (batch->cmt & 2) uvc |= PVR_UVCLAMP_V;
              if (batch->cms & 1) uvf |= PVR_UVFLIP_U;
              if (batch->cmt & 1) uvf |= PVR_UVFLIP_V;
              cxt.txr.uv_clamp = uvc; cxt.txr.uv_flip = uvf; }
            cxt.gen.culling = PVR_CULLING_NONE;
            cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
            cxt.gen.specular = 1;
            cxt.gen.fog_type = batch->fog ? PVR_FOG_VERTEX : PVR_FOG_DISABLE;
            cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
            cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
            cxt.blend.src = PVR_BLEND_SRCALPHA;
            cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
            cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
            if (batch->mul) { /* product: framebuffer x tile 1, unfogged (pass 3 fogs) */
                cxt.gen.fog_type = PVR_FOG_DISABLE;
                cxt.txr.env = PVR_TXRENV_MODULATE;
                cxt.blend.src = PVR_BLEND_DESTCOLOR;
                cxt.blend.dst = PVR_BLEND_ZERO;
                cxt.txr.alpha = PVR_TXRALPHA_DISABLE;
                if (batch->mul_eq) cxt.depth.comparison = PVR_DEPTHCMP_EQUAL;
            }
            pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
            pvr_poly_compile(&hdr, &cxt);
            SHZ_PREFETCH(&hdr);
            shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
            for (int i = batch->start; i < batch->start + batch->count; i += 3) {
                for (int j = 0; j < 3 && (i + j) < batch->start + batch->count; j++) {
                    MtxVert* mv = &sMultiTexVerts[i + j];
                    pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                    vert->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                    vert->x = mv->x; vert->y = mv->y; vert->z = mv->z;
                    if (mv->z > max_z) max_z = mv->z;
                    vert->u = mv->u; vert->v = mv->v;
                    vert->argb = mv->argb;
                    vert->oargb = mv->oargb;
                    pvr_dr_commit(vert);
                }
            }
            if (batch->mul && batch->fog) {
                /* pass 3: the fog the base pass left out, as the blender does it:
                   lerp(colour, fog colour, fog amount) */
                const u32 rgb = pvr_fog_rgb_now();
                pvr_poly_cxt_t fc;

                pvr_poly_cxt_col(&fc, PVR_LIST_TR_POLY);
                fc.gen.culling = PVR_CULLING_NONE;
                fc.gen.clip_mode = PVR_USERCLIP_INSIDE;
                fc.depth.comparison = batch->mul_eq ? PVR_DEPTHCMP_EQUAL : PVR_DEPTHCMP_GEQUAL;
                fc.depth.write = PVR_DEPTHWRITE_DISABLE;
                fc.blend.src = PVR_BLEND_SRCALPHA;
                fc.blend.dst = PVR_BLEND_INVSRCALPHA;
                pvr_poly_compile(&hdr, &fc);
                shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
                for (int i = batch->start; i < batch->start + batch->count; i += 3) {
                    for (int j = 0; j < 3 && (i + j) < batch->start + batch->count; j++) {
                        MtxVert* mv = &sMultiTexVerts[i + j];
                        pvr_vertex_t* vert = (pvr_vertex_t*)pvr_dr_target(sDrState);

                        vert->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                        vert->x = mv->x; vert->y = mv->y; vert->z = mv->z;
                        vert->u = 0; vert->v = 0;
                        vert->argb = (mv->oargb & 0xFF000000u) | rgb;
                        vert->oargb = 0;
                        pvr_dr_commit(vert);
                    }
                }
            }
            continue;
        }

        /* --- Stencil path for masked effects (fire/torch) --- */
        /* Pass B lays down the silhouette (and the base color); pass C adds the
           detail inside it. Which tile is which comes from the alpha combiner,
           not from the tile number -- see mtx_mask_is_tex1(). */
        TextureCacheEntry* mask_tex   = batch->mask_tex1 ? batch->texID : batch->tex0;
        TextureCacheEntry* detail_tex = batch->mask_tex1 ? batch->tex0  : batch->texID;
        int  mask_padW  = batch->mask_tex1 ? batch->padW  : batch->pad0W;
        int  mask_padH  = batch->mask_tex1 ? batch->padH  : batch->pad0H;
        u32  mask_cms   = batch->mask_tex1 ? batch->cms   : batch->cms0;
        u32  mask_cmt   = batch->mask_tex1 ? batch->cmt   : batch->cmt0;
        int  detail_padW = batch->mask_tex1 ? batch->pad0W : batch->padW;
        int  detail_padH = batch->mask_tex1 ? batch->pad0H : batch->padH;
        u32  detail_cms  = batch->mask_tex1 ? batch->cms0  : batch->cms;
        u32  detail_cmt  = batch->mask_tex1 ? batch->cmt0  : batch->cmt;

        /* --- Pass A: Alpha clear — DESTCOLOR/ZERO with white+alpha=0 --- */
        {
            pvr_poly_cxt_t cxt;
            pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
            cxt.gen.culling = PVR_CULLING_NONE;
            cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
            cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
            cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
            cxt.blend.src = PVR_BLEND_DESTCOLOR;
            cxt.blend.dst = PVR_BLEND_ZERO;
            pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
            pvr_poly_compile(&hdr, &cxt);
            SHZ_PREFETCH(&hdr);
            shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
            for (int i = batch->start; i < batch->start + batch->count; i += 3) {
                for (int j = 0; j < 3 && (i + j) < batch->start + batch->count; j++) {
                    MtxVert* mv = &sMultiTexVerts[i + j];
                    pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                    vert->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                    vert->x = mv->x; vert->y = mv->y; vert->z = mv->z;
                    vert->u = 0; vert->v = 0;
                    vert->argb = 0x00FFFFFF; /* white color, zero alpha */
                    vert->oargb = 0;
                    pvr_dr_commit(vert);
                }
            }
        }

        /* --- Pass B: Mask (tile 0) — SRCALPHA/INVSRCALPHA --- */
        if (mask_tex) {
            u32 fmt0 = pvr_tex_fmt_for(mask_tex->fmt, mask_tex->siz);
            pvr_poly_cxt_t cxt;
            pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY,
                              fmt0,// | PVR_TXRFMT_NONTWIDDLED,
                              mask_padW, mask_padH,
                              mask_tex->id, pvr_tex_filter());
            cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
            { int uvc = 0, uvf = 0;
              if (mask_cms & 2) uvc |= PVR_UVCLAMP_U;
              if (mask_cmt & 2) uvc |= PVR_UVCLAMP_V;
              if (mask_cms & 1) uvf |= PVR_UVFLIP_U;
              if (mask_cmt & 1) uvf |= PVR_UVFLIP_V;
              cxt.txr.uv_clamp = uvc; cxt.txr.uv_flip = uvf; }
            cxt.gen.culling = PVR_CULLING_NONE;
            cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
            cxt.gen.specular = 1;
            cxt.gen.fog_type = batch->fog ? PVR_FOG_VERTEX : PVR_FOG_DISABLE;
            cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
            cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
            cxt.blend.src = PVR_BLEND_SRCALPHA;
            cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
            cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
            pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
            pvr_poly_compile(&hdr, &cxt);
            SHZ_PREFETCH(&hdr);
            shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
            for (int i = batch->start; i < batch->start + batch->count; i += 3) {
                for (int j = 0; j < 3 && (i + j) < batch->start + batch->count; j++) {
                    MtxVert* mv = &sMultiTexVerts[i + j];
                    pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                    vert->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                    vert->x = mv->x; vert->y = mv->y; vert->z = mv->z;
                    vert->u = batch->mask_tex1 ? mv->u : mv->u0;
                    vert->v = batch->mask_tex1 ? mv->v : mv->v0;
                    vert->argb = mv->argb;
                    vert->oargb = mv->oargb;
                    pvr_dr_commit(vert);
                }
            }
        }

        /* --- Pass C: detail — DESTALPHA/ONE (masked by FB alpha) --- */
        if (detail_tex) {
            u32 bfmt = pvr_tex_fmt_for(detail_tex->fmt, detail_tex->siz);
            pvr_poly_cxt_t cxt;
            pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY,
                              bfmt,// | PVR_TXRFMT_NONTWIDDLED,
                              detail_padW, detail_padH,
                              detail_tex->id, pvr_tex_filter());
            cxt.txr.env = PVR_TXRENV_MODULATE;//ALPHA;
            { int uvc = 0, uvf = 0;
              if (detail_cms & 2) uvc |= PVR_UVCLAMP_U;
              if (detail_cmt & 2) uvc |= PVR_UVCLAMP_V;
              if (detail_cms & 1) uvf |= PVR_UVFLIP_U;
              if (detail_cmt & 1) uvf |= PVR_UVFLIP_V;
              cxt.txr.uv_clamp = uvc; cxt.txr.uv_flip = uvf; }
            cxt.gen.culling = PVR_CULLING_NONE;
            cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
            cxt.gen.specular = 1;
            cxt.gen.fog_type = batch->fog ? PVR_FOG_VERTEX : PVR_FOG_DISABLE;
            cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
            cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
            cxt.blend.src = PVR_BLEND_DESTALPHA;
            cxt.blend.dst = PVR_BLEND_ONE;
            cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
            pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
            pvr_poly_compile(&hdr, &cxt);
            SHZ_PREFETCH(&hdr);
            shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
            for (int i = batch->start; i < batch->start + batch->count; i += 3) {
                for (int j = 0; j < 3 && (i + j) < batch->start + batch->count; j++) {
                    MtxVert* mv = &sMultiTexVerts[i + j];
                    pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                    vert->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                    vert->x = mv->x; vert->y = mv->y; vert->z = mv->z;
                    if (mv->z > max_z) max_z = mv->z;
                    vert->u = batch->mask_tex1 ? mv->u0 : mv->u;
                    vert->v = batch->mask_tex1 ? mv->v0 : mv->v;
                    vert->argb = mv->argb;
                    vert->oargb = mv->oargb;
                    pvr_dr_commit(vert);
                }
            }
        }
    }

    sMultiTexVertCount  = 0;
    sMultiTexBatchCount = 0;
}


/* Which texel carries the SILHOUETTE in a masked two-texture effect.
   These DLs build alpha as  (detail - 1) * lodfrac + silhouette , so the alpha
   combiner's cycle-0 `d` term is the silhouette and the multiplied term is the
   detail noise. The two are freely swapped between objects: gEffFire1DL (Poe
   souls, torches) puts the silhouette in TEXEL0, gGiSkulltulaTokenFlameDL (gold
   skulltula token) uses the very same combiner with TEXEL0/TEXEL1 exchanged.
   Treating tile 0 as the silhouette unconditionally made the token's noise
   texture the mask -- it covers its whole 32x32 tile, so the stencil admitted
   the entire quad and the flame rendered as a solid block (HW 2026-09-09). */
static inline int mtx_mask_is_tex1(void) {
    return sCombinerState.ad0 == 2;   /* alpha cycle-0 `d` mux: 1 = TEXEL0, 2 = TEXEL1 */
}

/* The stencil chain (alpha clear, silhouette, ADDITIVE detail) is right for one
   alpha form only:  alpha = (detail - 1) * f + silhouette  -- the subtractive slot
   holds the literal 1 (G_ACMUX_1 = 6). That is every flame/aura/magic draw in the
   game (83 DLs). The other ~120 blended two-texture draws are plain lerps,
   alpha = (T1 - T0) * f + T0: room water, waterfall foam, ice, warp portals,
   Morpha's membrane. Routing those through the chain was the pre-existing look
   the June comment warned about: the additive pass blew the Gerudo Valley foam
   into an opaque white slab (HW 2026-09-11). They take the simple lerp instead.
   Blending must be on either way (the chain composes through FB alpha). */
static inline int mtx_needs_stencil(void) {
    TextureCacheEntry* t0 = sTiles[0].texture;
    int flame_form = sCombinerState.alpha_uses_texture && sCombinerState.ab0 == 6;
    return (flame_form && sBlendingEnabled) ||
           (t0 && pc_resolve_addr(t0->addr) == pc_resolve_addr(gDecorativeFlameMaskTex));
}

/* Start or continue a multi-tex batch for the given tile 1 texture */
static void mtx_ensure_batch(void) {
    TextureCacheEntry* entry = sTiles[1].texture;
    u32 cms = tile_eff_cm(sTiles[1].cms, sTiles[1].masks, sTiles[1].uls, sTiles[1].lrs);
    u32 cmt = tile_eff_cm(sTiles[1].cmt, sTiles[1].maskt, sTiles[1].ult, sTiles[1].lrt);

    if (!entry) {
        return;
    }

    if (sMultiTexBatchCount > 0) {
        MtxBatch* cur = &sMultiTexBatches[sMultiTexBatchCount - 1];
        if (cur->texID->id == entry->id && cur->cms == cms && cur->cmt == cmt &&
            cur->mask_tex1 == mtx_mask_is_tex1() && cur->mul == (int)sProdMulPass && cur->mul_eq == (int)sProdMulEq &&
            cur->sx1 == sPvrScisX1 && cur->sy1 == sPvrScisY1 && cur->sx2 == sPvrScisX2 && cur->sy2 == sPvrScisY2)
            return;  /* current batch still matches */
        cur->count = sMultiTexVertCount - cur->start;
    }
    if (sMultiTexBatchCount >= MAX_MTX_BATCHES) return;

    MtxBatch* b = &sMultiTexBatches[sMultiTexBatchCount++];
    b->start = sMultiTexVertCount;
    b->count = 0;
    b->sx1 = sPvrScisX1; b->sy1 = sPvrScisY1; b->sx2 = sPvrScisX2; b->sy2 = sPvrScisY2;
    b->texID = entry;
    b->padW  = entry->pow2Info.padded_w;
    b->padH  = entry->pow2Info.padded_h;
    b->cms   = cms;
    b->cmt   = cmt;
    /* Capture tile 0 (mask/base) for stencil passes */
    b->tex0  = sTiles[0].texture;
    b->pad0W = b->tex0 ? b->tex0->pow2Info.padded_w : 8;
    b->pad0H = b->tex0 ? b->tex0->pow2Info.padded_h : 8;
    b->cms0  = sTiles[0].cms;
    b->cmt0  = sTiles[0].cmt;
    /* Only use stencil masking for the decorative flame-mask effect (Poe souls,
       Freezard steam, etc.), keyed on the specific tile-0 texture. Everything else
       — Morpha's water, ground detail, skybox — must use the simple lerp, or the
       additive Pass C blows them out. */
    b->mul = sProdMulPass;
    b->mul_eq = sProdMulPass && sProdMulEq;
    b->needs_stencil = b->mul ? 0 : mtx_needs_stencil();
    b->fog = (sGeometryMode & G_FOG) && !sDoAdd && !sDamageFlash;
    b->mask_tex1 = mtx_mask_is_tex1();
}

/* One-way switch from OP to TR list mid-scene (for blended/alpha-tested geometry) */
static void __attribute__((unused)) pvr_ensure_tr_list(void) {
    if (sPvrOnTrList) return;
    flush_triangles();
    pvr_list_finish();                       /* finish OP */
    pvr_list_begin(PVR_LIST_TR_POLY);
    flush_multitex_pass2();                  /* pass 2 goes first on TR */
    pvr_dr_init(&sDrState);
    sPvrCurrentList = PVR_LIST_TR_POLY;
    sPvrOnTrList = 1;
    sPvrColDirty = 1;
    sPvrTexDirty = 1;
    sPvrNeedHeader = 1;
    pvr_submit_user_clip(sPvrScisX1, sPvrScisY1, sPvrScisX2, sPvrScisY2);
}


/* Start a new PT batch with the current render state compiled for PT list.
   Called when sPtBuffering is active and header state changes. */
static void pt_start_batch(void) {
    /* Finalize previous batch */
    if (sPtBatchCount > 0) {
        PtBatch* prev = &sPtBatches[sPtBatchCount - 1];
        if (prev->count == 0)
            prev->count = sPtVertCount - prev->start;
    }
    if (sPtBatchCount >= MAX_PT_BATCHES) return;

    PtBatch* b = &sPtBatches[sPtBatchCount++];
    b->start = sPtVertCount;
    b->count = 0;
    b->sx1 = sPvrScisX1; b->sy1 = sPvrScisY1; b->sx2 = sPvrScisX2; b->sy2 = sPvrScisY2;

    /* Compile header for PT list using current texture/color state */
    if ((sCurrentboundTexture != NULL) && (sCurrentboundTexture->id != 0)) {
        TexHandle texID = sCurrentboundTexture->id;
        int tw = sCurrentboundTexture->pow2Info.padded_w;
        int th = sCurrentboundTexture->pow2Info.padded_h;
        u32 pfmt = pvr_tex_fmt_for(sCurrentboundTexture->fmt, sCurrentboundTexture->siz);
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_txr(&cxt, PVR_LIST_PT_POLY,
                          pfmt,// | PVR_TXRFMT_NONTWIDDLED,
                          tw, th, texID, pvr_tex_filter());
        cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
        u32 cms = tile_eff_cm(sTiles[0].cms, sTiles[0].masks, sTiles[0].uls, sTiles[0].lrs) &
                  ~(u32)(sCurrentboundTexture->pad[1] & 1);
        u32 cmt = tile_eff_cm(sTiles[0].cmt, sTiles[0].maskt, sTiles[0].ult, sTiles[0].lrt) &
                  ~(u32)((sCurrentboundTexture->pad[1] >> 1) & 1);
        int uv_clamp = 0, uv_flip = 0;
        if (cms & 2) uv_clamp |= PVR_UVCLAMP_U;
        if (cmt & 2) uv_clamp |= PVR_UVCLAMP_V;
        if (cms & 1) uv_flip  |= PVR_UVFLIP_U;
        if (cmt & 1) uv_flip  |= PVR_UVFLIP_V;
        cxt.txr.uv_clamp = uv_clamp;
        cxt.txr.uv_flip  = uv_flip;
        cxt.gen.specular = 1;
//        if(sFogChanged) {
            cxt.gen.fog_type = ((sGeometryMode & G_FOG) && !sDoAdd && !sDamageFlash && !sProdMulPass) ? PVR_FOG_VERTEX
                                                                                                    : PVR_FOG_DISABLE;
//        }

        cxt.gen.culling = pvr_cull_mode();
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = (sDepthTestEnabled || sPvrCurrentList == PVR_LIST_OP_POLY) ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS; /* OPA-phase no-z: sky, see SKY_Z_START */
        cxt.depth.write = sDepthWriteEnabled ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;
        cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
        pvr_poly_compile(&b->hdr, &cxt);
    } else {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, PVR_LIST_PT_POLY);
        cxt.gen.specular = 1;
//if(sFogChanged != 2) {
        cxt.gen.fog_type = PVR_FOG_DISABLE; /* untextured: fog baked into the vertex colour */
//} else {
//        cxt.gen.fog_type = ((sGeometryMode & G_FOG) && !sDoAdd) ? PVR_FOG_TABLE : PVR_FOG_DISABLE;
//}
        cxt.gen.culling = pvr_cull_mode();
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = (sDepthTestEnabled || sPvrCurrentList == PVR_LIST_OP_POLY) ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS; /* OPA-phase no-z: sky, see SKY_Z_START */
        cxt.depth.write = sDepthWriteEnabled ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;
        pvr_poly_compile(&b->hdr, &cxt);
    }
}

/* Flush buffered PT geometry onto PVR_LIST_PT_POLY.
   Called at end of frame after TR list is finished. */
static void flush_pt_buffer(void) {
    if (sPtVertCount == 0) return;
    int cx1 = -1, cy1 = -1, cx2 = -1, cy2 = -1;   /* user clip currently submitted on this list */

    /* Finalize last batch count */
    if (sPtBatchCount > 0) {
        PtBatch* last = &sPtBatches[sPtBatchCount - 1];
        if (last->count == 0)
            last->count = sPtVertCount - last->start;
    }
    if (sPtCut > 0)
        for (int b = 0; b < sPtBatchCount; b++)
            defer_apply_cut(&sPtBatches[b].start, &sPtBatches[b].count, sPtCut);

    for (int b = 0; b < sPtBatchCount; b++) {
        PtBatch* batch = &sPtBatches[b];
        if (batch->count < 3) continue;
        /* Re-assert the scissor the batch was captured under. N64: View_ApplyLetterbox
           scissors OPA/XLU to exclude the letterbox bars and the RDP never draws
           there; every deferred flush must carry its own user clip (32px tiles). */
        if (batch->sx1 != cx1 || batch->sy1 != cy1 || batch->sx2 != cx2 || batch->sy2 != cy2) {
            cx1 = batch->sx1; cy1 = batch->sy1; cx2 = batch->sx2; cy2 = batch->sy2;
            pvr_submit_user_clip(cx1, cy1, cx2, cy2);
        }

        /* Submit the pre-compiled header */
        SHZ_PREFETCH(&batch->hdr);
        shz_sq_memcpy32_1(pvr_dr_target(sDrState), &batch->hdr);

        for (int i = batch->start; i < batch->start + batch->count; i += 3) {
            for (int j = 0; j < 3 && (i + j) < batch->start + batch->count; j++) {
                MtxVert* mv = &sPtVerts[i + j];
                pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                vert->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                vert->x = mv->x;
                vert->y = mv->y;
                vert->z = mv->z;
                if (mv->z > max_z) max_z = mv->z;
                vert->u = mv->u;
                vert->v = mv->v;
                vert->argb = mv->argb;
                vert->oargb = mv->oargb;
                pvr_dr_commit(vert);
            }
        }
    }

    sPtVertCount  = 0;
    sPtBatchCount = 0;
}

/* Start a new TR batch with the current render state compiled for TR list.
   Called when sTrBuffering is active and header state changes. Clone of
   pt_start_batch; PVR_LIST_TR_POLY defaults blend to SRCALPHA/INVSRCALPHA. */
static void tr_start_batch(void) {
    if (sTrBatchCount > 0) {
        TrBatch* prev = &sTrBatches[sTrBatchCount - 1];
        if (prev->count == 0)
            prev->count = sTrVertCount - prev->start;
    }
    if (sTrBatchCount >= MAX_TR_BATCHES) return;

    TrBatch* b = &sTrBatches[sTrBatchCount++];
    b->start = sTrVertCount;
    b->count = 0;
    b->is_mod = 0;
    b->sx1 = sPvrScisX1; b->sy1 = sPvrScisY1; b->sx2 = sPvrScisX2; b->sy2 = sPvrScisY2;

    if (sLensBracket) {
        /* Lens bracket: compile a modifier-affected header; param set 2
           (inside the TR_MOD circle volume) is written at flush time. */
        pvr_poly_cxt_t cxt;
        if ((sCurrentboundTexture != NULL) && (sCurrentboundTexture->id != 0)) {
            TexHandle texID = sCurrentboundTexture->id;
            int tw = sCurrentboundTexture->pow2Info.padded_w;
            int th = sCurrentboundTexture->pow2Info.padded_h;
            u32 pfmt = pvr_tex_fmt_for(sCurrentboundTexture->fmt, sCurrentboundTexture->siz);
            pvr_poly_cxt_txr_mod(&cxt, PVR_LIST_TR_POLY,
                                 pfmt, tw, th, texID, pvr_tex_filter(),
                                 pfmt, tw, th, texID, pvr_tex_filter());
            cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
            cxt.txr2.env = PVR_TXRENV_MODULATEALPHA;
            {
                u32 cms = tile_eff_cm(sTiles[0].cms, sTiles[0].masks, sTiles[0].uls, sTiles[0].lrs);
                u32 cmt = tile_eff_cm(sTiles[0].cmt, sTiles[0].maskt, sTiles[0].ult, sTiles[0].lrt);
                int uvc = 0, uvf = 0;
                if (cms & 2) uvc |= PVR_UVCLAMP_U;
                if (cmt & 2) uvc |= PVR_UVCLAMP_V;
                if (cms & 1) uvf |= PVR_UVFLIP_U;
                if (cmt & 1) uvf |= PVR_UVFLIP_V;
                cxt.txr.uv_clamp = uvc;  cxt.txr.uv_flip = uvf;
                cxt.txr2.uv_clamp = uvc; cxt.txr2.uv_flip = uvf;
            }
            cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
            cxt.txr2.alpha = PVR_TXRALPHA_ENABLE;
            b->is_mod = 1;
        } else {
            pvr_poly_cxt_col_mod(&cxt, PVR_LIST_TR_POLY);
            b->is_mod = 2;
        }
        cxt.gen.specular = 1;
        cxt.gen.fog_type = PVR_FOG_DISABLE; /* untextured: fog baked into the vertex colour */
        cxt.gen.culling = pvr_cull_mode();
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = (sDepthTestEnabled || sPvrCurrentList == PVR_LIST_OP_POLY) ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS; /* OPA-phase no-z: sky, see SKY_Z_START */
        cxt.depth.write = sDepthWriteEnabled ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;
        cxt.blend.src = PVR_BLEND_SRCALPHA;   cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
        cxt.blend.src2 = PVR_BLEND_SRCALPHA;  cxt.blend.dst2 = PVR_BLEND_INVSRCALPHA;
        pvr_poly_mod_compile(&b->hdr, &cxt);
        sLensVolNeeded = 1;
        return;
    }

    if ((sCurrentboundTexture != NULL) && (sCurrentboundTexture->id != 0)) {
        TexHandle texID = sCurrentboundTexture->id;
        int tw = sCurrentboundTexture->pow2Info.padded_w;
        int th = sCurrentboundTexture->pow2Info.padded_h;
        u32 pfmt = pvr_tex_fmt_for(sCurrentboundTexture->fmt, sCurrentboundTexture->siz);
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY,
                          pfmt,// | PVR_TXRFMT_NONTWIDDLED,
                          tw, th, texID, pvr_tex_filter());
        cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
        u32 cms = tile_eff_cm(sTiles[0].cms, sTiles[0].masks, sTiles[0].uls, sTiles[0].lrs) &
                  ~(u32)(sCurrentboundTexture->pad[1] & 1);
        u32 cmt = tile_eff_cm(sTiles[0].cmt, sTiles[0].maskt, sTiles[0].ult, sTiles[0].lrt) &
                  ~(u32)((sCurrentboundTexture->pad[1] >> 1) & 1);
        int uv_clamp = 0, uv_flip = 0;
        if (cms & 2) uv_clamp |= PVR_UVCLAMP_U;
        if (cmt & 2) uv_clamp |= PVR_UVCLAMP_V;
        if (cms & 1) uv_flip  |= PVR_UVFLIP_U;
        if (cmt & 1) uv_flip  |= PVR_UVFLIP_V;
        cxt.txr.uv_clamp = uv_clamp;
        cxt.txr.uv_flip  = uv_flip;
        cxt.gen.specular = 1;
//        if (sFogChanged != 2) {
            cxt.gen.fog_type = ((sGeometryMode & G_FOG) && !sDoAdd && !sDamageFlash && !sProdMulPass) ? PVR_FOG_VERTEX
                                                                                                    : PVR_FOG_DISABLE;
//        } else {
//            cxt.gen.fog_type = ((sGeometryMode & G_FOG) && !sDoAdd) ? PVR_FOG_TABLE : PVR_FOG_DISABLE;
//        }
        cxt.gen.culling = pvr_cull_mode();
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = (sDepthTestEnabled || sPvrCurrentList == PVR_LIST_OP_POLY) ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS; /* OPA-phase no-z: sky, see SKY_Z_START */
        cxt.depth.write = sDepthWriteEnabled ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;
        cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
        pvr_poly_compile(&b->hdr, &cxt);
    } else {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
        cxt.gen.specular = 1;
//        if (sFogChanged != 2) {
            cxt.gen.fog_type = PVR_FOG_DISABLE; /* untextured: fog baked into the vertex colour */
//        } else {
//            cxt.gen.fog_type = ((sGeometryMode & G_FOG) && !sDoAdd) ? PVR_FOG_TABLE : PVR_FOG_DISABLE;
//        }
        cxt.gen.culling = pvr_cull_mode();
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = (sDepthTestEnabled || sPvrCurrentList == PVR_LIST_OP_POLY) ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS; /* OPA-phase no-z: sky, see SKY_Z_START */
        cxt.depth.write = sDepthWriteEnabled ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;
        pvr_poly_compile(&b->hdr, &cxt);
    }
}

/* Defer a 2D quad onto the TR batch buffer (chronological, like the lens
   primes on PT). Blended/alpha 2D submitted while the OP list is open renders
   with blending IGNORED (menus draw their UI in POLY_OPA: file select, map
   select, game over -- the "PT/TR on OP" glitch). Returns 0 if full so the
   caller can fall back to a live submit. */
static int tr_defer_quad_2d(const pvr_poly_hdr_t* hdr, float x0, float y0, float x1, float y1,
                            float z, float u0, float v0, float u1, float v1, u32 argb) {
    TrBatch* b = NULL;
    if (sTrVertCount + 6 > MAX_TR_VERTS)
        return 0;
    if (sTrBatchCount > 0) {
        TrBatch* prev = &sTrBatches[sTrBatchCount - 1];
        if (prev->count == 0)
            prev->count = sTrVertCount - prev->start;
        /* Coalesce runs of identical-state quads (text glyphs: one texrect per
           glyph would burn a batch each and blow the 256-batch cap on text-
           heavy menus). Only extend a batch this function created (count is a
           multiple of 6) whose verts are still the tail of the array. */
        if (!prev->is_mod && prev->count > 0 && (prev->count % 6) == 0 &&
            prev->start + prev->count == sTrVertCount &&
            prev->sx1 == sPvrScisX1 && prev->sy1 == sPvrScisY1 &&
            prev->sx2 == sPvrScisX2 && prev->sy2 == sPvrScisY2 &&
            memcmp(&prev->hdr, hdr, sizeof(*hdr)) == 0) {
            b = prev;
            b->count += 6;
        }
    }
    if (b == NULL) {
        if (sTrBatchCount >= MAX_TR_BATCHES)
            return 0;
        b = &sTrBatches[sTrBatchCount++];
        b->start = sTrVertCount;
        b->count = 6;
        b->is_mod = 0;
        b->hdr = *hdr;
        b->sx1 = sPvrScisX1; b->sy1 = sPvrScisY1; b->sx2 = sPvrScisX2; b->sy2 = sPvrScisY2;
    }
    /* same corner layout as pvr_submit_quad_tex, as two tris */
    static const int ix[6] = { 0, 1, 2, 2, 1, 3 };
    float vx[4] = { x0, x1, x0, x1 };
    float vy[4] = { y0, y0, y1, y1 };
    float vu[4] = { u0, u1, u0, u1 };
    float vv[4] = { v0, v0, v1, v1 };
    for (int i = 0; i < 6; i++) {
        MtxVert* mv = &sTrVerts[sTrVertCount++];
        mv->x = vx[ix[i]]; mv->y = vy[ix[i]]; mv->z = z;
        mv->u = vu[ix[i]]; mv->v = vv[ix[i]];
        mv->u0 = 0.0f; mv->v0 = 0.0f;
        mv->argb = argb; mv->oargb = sQuadOargb;
    }
    sPvrNeedHeader = 1;   /* next live batch must not merge into this one */
    return 1;
}

/* Flush buffered TR geometry onto PVR_LIST_TR_POLY. Called at end of frame
   after OP is finished and the TR list is open. */
static void flush_deferred_tr(void) {
    if (sTrVertCount == 0) return;
    int cx1 = -1, cy1 = -1, cx2 = -1, cy2 = -1;   /* user clip currently submitted on this list */

    if (sTrBatchCount > 0) {
        TrBatch* last = &sTrBatches[sTrBatchCount - 1];
        if (last->count == 0)
            last->count = sTrVertCount - last->start;
    }
    if (sTrCut > 0)
        for (int b = 0; b < sTrBatchCount; b++)
            defer_apply_cut(&sTrBatches[b].start, &sTrBatches[b].count, sTrCut);

    for (int b = 0; b < sTrBatchCount; b++) {
        TrBatch* batch = &sTrBatches[b];
        if (batch->count < 3) continue;
        /* Re-assert the scissor the batch was captured under (see flush_pt_buffer). */
        if (batch->sx1 != cx1 || batch->sy1 != cy1 || batch->sx2 != cx2 || batch->sy2 != cy2) {
            cx1 = batch->sx1; cy1 = batch->sy1; cx2 = batch->sx2; cy2 = batch->sy2;
            pvr_submit_user_clip(cx1, cy1, cx2, cy2);
        }

        SHZ_PREFETCH(&batch->hdr);
        shz_sq_memcpy32_1(pvr_dr_target(sDrState), &batch->hdr);

        for (int i = batch->start; i < batch->start + batch->count; i += 3) {
            for (int j = 0; j < 3 && (i + j) < batch->start + batch->count; j++) {
                MtxVert* mv = &sTrVerts[i + j];
                if (batch->is_mod) {
                    /* Two-parameter (modifier-affected) vertex. Param 1 = outside
                       the circle volume, param 2 = inside. SHOW rooms are visible
                       inside; HIDE rooms are visible outside. */
                    u32 a_vis = mv->argb;
                    u32 a_hid = mv->argb & 0x00FFFFFFu;
                    u32 argb_out = sLensShow ? a_hid : a_vis;
                    u32 argb_in  = sLensShow ? a_vis : a_hid;
                    if (batch->is_mod == 1) {
                        pvr_vertex_tpcm_t *vt = (pvr_vertex_tpcm_t *)pvr_dr_target(sDrState);
                        vt->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                        vt->x = mv->x; vt->y = mv->y; vt->z = mv->z;
                        if (mv->z > max_z) max_z = mv->z;
                        vt->u0 = mv->u; vt->v0 = mv->v;
                        vt->argb0 = argb_out; vt->oargb0 = mv->oargb;
                        pvr_dr_commit(vt);
                        uint32_t *w = (uint32_t *)pvr_dr_target(sDrState);
                        ((float *)w)[0] = mv->u;   /* u1 */
                        ((float *)w)[1] = mv->v;   /* v1 */
                        w[2] = argb_in;            /* argb1 */
                        w[3] = mv->oargb;          /* oargb1 */
                        w[4] = w[5] = w[6] = w[7] = 0;
                        pvr_dr_commit(w);
                    } else {
                        pvr_vertex_pcm_t *vc = (pvr_vertex_pcm_t *)pvr_dr_target(sDrState);
                        vc->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                        vc->x = mv->x; vc->y = mv->y; vc->z = mv->z;
                        if (mv->z > max_z) max_z = mv->z;
                        vc->argb0 = argb_out;
                        vc->argb1 = argb_in;
                        vc->d1 = vc->d2 = 0;
                        pvr_dr_commit(vc);
                    }
                    continue;
                }
                pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                vert->flags = (j == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                vert->x = mv->x;
                vert->y = mv->y;
                vert->z = mv->z;
                if (mv->z > max_z) max_z = mv->z;
                vert->u = mv->u;
                vert->v = mv->v;
                vert->argb = mv->argb;
                vert->oargb = mv->oargb;
                pvr_dr_commit(vert);
            }
        }
    }

    sTrVertCount  = 0;
    sTrBatchCount = 0;
}

/* Submit an untextured quad (2 tris) via DR - used for fillrect.  */
static int sPvrNoDepthColList = -1;
static void pvr_submit_quad_col(float x0, float y0, float x1, float y1, float z, u32 argb) {
#ifdef DC_BOOT_TRACE
    if ((sDbgFrameNo % 100) == 0 && (x1 - x0) > 300.0f && (y1 - y0) > 200.0f) {
        printf("BIGCOL f%u list %d %.0f,%.0f-%.0f,%.0f z %.5f argb %08X maxZ %.5f\n", (unsigned)sDbgFrameNo, (int)sPvrCurrentList, (double)x0,
               (double)y0, (double)x1, (double)y1, (double)z, (unsigned)argb, (double)sFrameMaxZ);
    }
#endif
    SHZ_PREFETCH(&sPvrHdrNoDepthCol);
    /* Rebuild header if list type changed */
//    if (sPvrNoDepthColList != sPvrCurrentList) {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, sPvrCurrentList);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.gen.specular = 0;
        cxt.depth.comparison = /* sDepthTestEnabled ? PVR_DEPTHCMP_GEQUAL : */ PVR_DEPTHCMP_ALWAYS ;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;//ENABLE;
        pvr_poly_compile(&sPvrHdrNoDepthCol, &cxt);
        sPvrNoDepthColList = sPvrCurrentList;
//    }
    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &sPvrHdrNoDepthCol);
    sPvrFrameBytes += 32;

    float vx[4], vy[4];

    vx[0] = x0; vy[0] = y0;
    vx[1] = x1; vy[1] = y0;
    vx[2] = x0; vy[2] = y1;
    vx[3] = x1; vy[3] = y1;

//    float zp = ((argb & 0x00ffffff) && (sPvrCurrentList == PVR_LIST_TR_POLY)) ? z * 128.0f : z;

    for (int i = 0; i < 4; i++) {
        pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
        vert->flags = ((i == 3)) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        vert->x = vx[i]; vert->y = vy[i]; vert->z = z; //zp;
        vert->argb = argb; vert->oargb = 0;
        pvr_dr_commit(vert);
    }
    sPvrFrameBytes += 4 * 32;
    sPvrNeedHeader = 1;
    sPvrColDirty = 1;
    sPvrTexDirty = 1;
}

/* Submit a textured quad (2 tris) via DR - used for texrect/BG */
static void pvr_submit_quad_tex(float x0, float y0, float x1, float y1, float z,
                                float u0, float v0, float u1, float v1, u32 argb, int flip) {
#ifdef DC_BOOT_TRACE
    if ((sDbgFrameNo % 100) == 0 && (x1 - x0) > 300.0f && (y1 - y0) > 200.0f) {
        printf("BIGTEX f%u list %d %.0f,%.0f-%.0f,%.0f z %.5f argb %08X maxZ %.5f\n", (unsigned)sDbgFrameNo, (int)sPvrCurrentList, (double)x0,
               (double)y0, (double)x1, (double)y1, (double)z, (unsigned)argb, (double)sFrameMaxZ);
    }
#endif
    float vx[4], vy[4], vu[4], vv[4];

    vx[0] = x0; vy[0] = y0; vu[0] = u0; vv[0] = v0;
    vx[1] = x1; vy[1] = y0; vu[1] = u1; vv[1] = v0;
    vx[2] = x0; vy[2] = y1; vu[2] = u0; vv[2] = v1;
    vx[3] = x1; vy[3] = y1; vu[3] = u1; vv[3] = v1;

    for (int i = 0; i < 4; i++) {
        pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
        vert->flags = ((i == 3)) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        vert->x = vx[i]; vert->y = vy[i]; vert->z = z;
        vert->u = vu[i]; vert->v = vv[i];
        vert->argb = argb; vert->oargb = sQuadOargb;
        pvr_dr_commit(vert);
    }
    sPvrFrameBytes += 4 * 32;
    sPvrNeedHeader = 1;
}

/* Submit PVR polygon header lazily — called before first vertex of each batch */
/* Lazily resolve the rendertile texture if dirty. Resolving can switch the texture recolour
   or product bake on or off, which changes how the combiner is evaluated (sDoAdd), so
   emit_triangle_fast resolves first, then rebuilds the emit cache, then writes the header. */
int gDcProdCaller; /* DC_PROD_TRACE_A0: 1 triangle emit, 2 texrect */
static void pvr_resolve_rendertile(void) {
    if (sTiles[G_TX_RENDERTILE].texDirty) {
        gDcProdCaller = 1;
        resolve_tile_texture(G_TX_RENDERTILE);
#ifdef DC_EMIT_STATS
        {
            extern u32 gDcEsResolve, gDcEsResolveSame;
            gDcEsResolve++;
            if (sCurrentboundTexture == sTiles[G_TX_RENDERTILE].texture) gDcEsResolveSame++;
        }
#endif
//        if ((sCurrentboundTexture != NULL) && (sCurrentboundTexture->id != sTiles[G_TX_RENDERTILE].texture->id)) {
        if (sCurrentboundTexture != sTiles[G_TX_RENDERTILE].texture) {
            sCurrentboundTexture = sTiles[G_TX_RENDERTILE].texture;
            sEmitCacheDirty = 1;   /* texture scale/dims changed */
            sCurrentTexWidth = sTiles[G_TX_RENDERTILE].width;
            sCurrentTexHeight = sTiles[G_TX_RENDERTILE].height;
            get_texture_uv_scale(sCurrentboundTexture, &sCurrentTexUScale, &sCurrentTexVScale);
            sPvrTexDirty = 1;
        }
    }
}

static void pvr_ensure_header(void) {
    if (!sPvrNeedHeader) return;
#ifdef DC_EMIT_STATS
    gDcEsHdr++;
#endif
    /* Each new batch inside the menu bands is a later draw: bump the layer. */
    if (sPauseMenuNear || sPauseUINear) sMenuLayer++;
    pvr_resolve_rendertile();

    if (sTrBuffering) {
        /* Start a new TR batch with current state compiled for TR list */
        tr_start_batch();
        sPvrNeedHeader = 0;
        return;
    }

    if (sPtBuffering) {
        /* Start a new PT batch with current state compiled for PT list */
        pt_start_batch();
        sPvrNeedHeader = 0;
        return;
    }

    if ((sCurrentboundTexture != NULL) && (sCurrentboundTexture->id != 0)) {
        SHZ_PREFETCH(&sPvrHdrTex);
        if (sPvrTexDirty || (sPvrHdrTexId != sCurrentboundTexture->id)) {
#ifdef DC_EMIT_STATS
            gDcEsRebuild++;
#endif
            pvr_rebuild_tex_header(sCurrentboundTexture);
            sPvrTexDirty = 0;
        }
        shz_sq_memcpy32_1(pvr_dr_target(sDrState), &sPvrHdrTex);
        sPvrFrameBytes += 32;
    } else {
        SHZ_PREFETCH(&sPvrHdrCol);
        if (sPvrColDirty) {
            pvr_rebuild_col_header();
            sPvrColDirty = 0;
        }
        shz_sq_memcpy32_1(pvr_dr_target(sDrState), &sPvrHdrCol);
        sPvrFrameBytes += 32;
    }
    sPvrNeedHeader = 0;
}

static void flush_multitex_pass2(void);
void flush_triangles(void) {
    /* Vertices already submitted directly to PVR store queue.
       Just mark that the next batch needs a fresh header. */
    sPvrNeedHeader = 1;
    /* Live on the TR list (past the OPA->XLU boundary): submit the buffered second passes of
       two-texture draws now, right after their first pass. Left to the end of the frame they
       landed after the HUD, which the TR list's submission order (presort) then drew under:
       a dark box behind the three-day clock in Mountain Village, or a washed-out clock. */
    if (sPvrOnTrList && sMultiTexVertCount > 0 && !sTrBuffering && !sPtBuffering) {
        flush_multitex_pass2();
        pvr_submit_user_clip(sPvrScisX1, sPvrScisY1, sPvrScisX2, sPvrScisY2);
    }
}
// ============================================================================

/* ==== Lens of Truth (modifier-volume masking) ================================
   N64 mechanism (z_actor.c Actor_DrawLensActors): a FULL-SCREEN texrect with
   G_ZS_PRIM + SetPrimDepth(0,0). Texture: the I8 64x64 circle quadrant,
   MIRRORed into a 128x128 window at the tile's uls/ult; beyond the window the
   N64 tile CLAMP holds the opaque outer texel (74). Where the combined alpha
   passes, the rect writes NEAREST depth (Z_UPD), z-rejecting later z-tested
   draws. SHOW_ACTORS rooms: alpha = TEXEL0 (mask OUTSIDE the circle) + the
   same rect draws the red shroud; HIDE rooms: depth-only, inverted alpha
   (74 - TEXEL0, mask INSIDE), and a later Z-less texrect draws the tint.
   DC: a depth-write mask cannot work on PVR -- the hardware depth-tests the
   ENTIRE PT+TR phases against it (world cutouts, blended world and the
   multitex ground pass all vanished in the masked region on HW). Instead the
   mask texrect only ARMS the circle (position/radius/polarity); the
   'LNS1'..'LNS0' sentinels around the lens-actor draws route that geometry --
   and only it -- through modifier-affected TR batches, and a circle modifier
   volume on TR_MOD flips them to their hidden parameter set per pixel. The
   visible shroud/glasses pass is drawn here from a baked pre-mirrored 128x128
   window texture with true texel-space UVs (PVR clamp = N64 tile clamp),
   because the generic 2D path cannot express mirror+clamp.
   The asset is compiled as u64 words -> on little-endian SH4 each 8-byte
   group is byte-reversed; the bake reads offset^7 (swap_bytes_64 equivalent). */

static pvr_ptr_t lens_visible_tex(u32 texAddr) {
    if (sLensVisTexPvr != NULL && sLensVisSrc == texAddr)
        return sLensVisTexPvr;
    const u8* src = (const u8*)pc_resolve_addr(texAddr);
    if (src == NULL)
        return NULL;
    for (int y = 0; y < 128; y++) {
        int sy = (y < 64) ? y : 127 - y;
        u16* drow = &sTexDataBuf[y * 128];
        for (int x = 0; x < 128; x++) {
            int sx = (x < 64) ? x : 127 - x;
            u8 I = src[(sy * 64 + sx) ^ 7];
            u16 n = I >> 4;                    /* intensity+alpha, modulated by prim */
            drow[x] = (n << 12) | (n << 8) | (n << 4) | n;
        }
    }
    /* Measure the circle radius for the modifier volume: on the window's
       center row (source y=63, the row nearest the mirror seam), walk from the
       seam (x=63) outward and count how far the inside (I < 74) extends. */
    {
        int r = 0;
        for (int x = 63; x >= 0; x--) {
            u8 I = src[(63 * 64 + x) ^ 7];
            if (I < 74) r = 64 - x;
        }
        if (r > 2) sLensRadTex = (float)r;
    }
    if (sLensVisTexPvr == NULL)
        sLensVisTexPvr = pvr_mem_malloc(128 * 128 * 2);
        if (!sLensVisTexPvr && sOomLogged < 64) { sOomLogged++; printf("PVROOM: lens alloc failed (vram free %u)\n", (unsigned)pvr_mem_available()); }
    if (sLensVisTexPvr == NULL) {
        if (sLensLog < 8) { sLensLog++; printf("LENS: visible tex VRAM OOM\n"); }
        return NULL;
    }
    pvr_txr_load_ex(sTexDataBuf, sLensVisTexPvr, 128, 128, PVR_TXRLOAD_16BPP);
    sLensVisSrc = texAddr;
    return sLensVisTexPvr;
}

/* The visible half of the lens overlay (red shroud in SHOW rooms, the tint in
   HIDE rooms): the baked window texture modulated by the combiner colour,
   drawn live like a normal 2D texrect. */
static void lens_draw_visible(float x0, float y0, float x1, float y1,
                              float lu0, float lv0, float lu1, float lv1,
                              u32 argb, u32 texAddr) {
    pvr_ptr_t tex = lens_visible_tex(texAddr);
    if (tex == NULL)
        return;
    pvr_poly_cxt_t cxt;
    pvr_poly_cxt_txr(&cxt, sPvrCurrentList, PVR_TXRFMT_ARGB4444, 128, 128, tex, pvr_tex_filter());
    cxt.gen.culling      = PVR_CULLING_NONE;
    cxt.gen.clip_mode    = PVR_USERCLIP_INSIDE;
    cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
    cxt.depth.write      = PVR_DEPTHWRITE_DISABLE;   /* CLD_SURF never writes Z */
    cxt.blend.src        = PVR_BLEND_SRCALPHA;
    cxt.blend.dst        = PVR_BLEND_INVSRCALPHA;
    cxt.txr.env          = PVR_TXRENV_MODULATEALPHA;
    cxt.txr.alpha        = PVR_TXRALPHA_ENABLE;
    cxt.txr.uv_clamp     = PVR_UVCLAMP_U | PVR_UVCLAMP_V;
    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
    pvr_poly_compile(&hdr, &cxt);
    SHZ_PREFETCH(&hdr);
    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
    sPvrFrameBytes += 32;
    s2DDepth += OVERLAY_Z_STEP;
    pvr_submit_quad_tex(x0, y0, x1, y1, s2DDepth * 1e6f, lu0, lv0, lu1, lv1, argb, 0);
}

static void draw_texrect_impl(u32 w0, u32 w1, u32 w2, u32 w3, int flip);
#ifdef DC_BOOT_TRACE
static u32 sDbg_draw_texrect_n;
static uint64_t sDbg_draw_texrect_ns;
#endif
static void draw_texrect(u32 w0, u32 w1, u32 w2, u32 w3, int flip) {
    if (sPvrOnTrList && sMultiTexVertCount > 0) flush_triangles(); /* pending 2nd passes go first */
#ifdef DC_BOOT_TRACE
    uint64_t _t = timer_ns_gettime64();
    draw_texrect_impl(w0, w1, w2, w3, flip);
    sDbg_draw_texrect_n++;
    sDbg_draw_texrect_ns += timer_ns_gettime64() - _t;
#else
    draw_texrect_impl(w0, w1, w2, w3, flip);
#endif
}
/* Is the current draw blended with a final alpha that is 0 for every pixel? Cycle 1's alpha
   (what get_combiner_color outputs) is (A - B) * C + D; with D = 0 it is 0 when C is a
   constant at 0 (PRIM or ENV alpha, PRIM_LOD, 0) or A and B are the same input. Only for
   blended draws that write no depth (skipping them changes nothing behind them), in 1- or
   2-cycle mode (copy and fill modes bypass the combiner). Two-texture draws too: on the N64
   the blend uses the combiner's alpha whatever the DC path would be. Used for triangles
   (push_triangle, which also leaves ortho draws alone) and texture rectangles: the opening's
   Majora's Mask swirl is 12 rectangles of TEX0 + (TEX1 - PRIM) * PRIM_LOD at PRIM alpha 0,
   left in the display list through the whole Clock Town and inn part of the intro, and each
   re-baked every third frame (tile 1 scrolls): ~4 bakes, ~10 ms a frame, for nothing on
   screen. -DDC_NO_INVIS_SKIP draws them. */
static int draw_alpha_zero(void) {
#ifdef DC_NO_INVIS_SKIP
    return 0;
#endif
    const __typeof__(sCombinerState)* c = &sCombinerState;
    float k;

    if (!sBlendingEnabled || sDepthWriteEnabled || c->ad1 != 7) return 0;
    if (((sOtherModeH >> G_MDSFT_CYCLETYPE) & 3) >= (G_CYC_COPY >> G_MDSFT_CYCLETYPE)) return 0;
    if (c->aa1 == c->ab1) return 1;
    switch (c->ac1) {
        case 3: k = sPrimColor[3]; break;
        case 5: k = sEnvColor[3]; break;
        case 6: k = sPrimLodFrac; break;
        case 7: k = 0.0f; break;
        default: return 0;
    }
    return k < 0.5f / 255.0f;
}
#ifdef DC_PROFILE
static u32 sInvisRects;
#endif

static void draw_texrect_impl(u32 w0, u32 w1, u32 w2, u32 w3, int flip) {
    if (draw_alpha_zero()) {
#ifdef DC_PROFILE
        sInvisRects++;
#endif
        return;
    }
    PROF_BEGIN(sPF_Draw2D);
    flush_triangles();

    u32 xh = (w0 >> 12) & 0xFFF;
    u32 yh = (w0) & 0xFFF;
    int tile = (w1 >> 24) & 0x7;
    u32 xl = (w1 >> 12) & 0xFFF;
    u32 yl = (w1) & 0xFFF;
    s16 s = (s16)(w2 >> 16);
    s16 t = (s16)(w2 & 0xFFFF);
    s16 dsdx = (s16)(w3 >> 16);
    s16 dtdy = (s16)(w3 & 0xFFFF);

    /* The RDP fills whole native pixels: a rect whose lower/right edge is a fraction
       short (the usual "y2 - 1" in 10.2) still covers that last row/column. At 2x the
       fraction leaves a screen row that nothing covers, e.g. the gap where a boss
       title card's two strips (32 + 8 rows) meet. Round those edges up. */
    xh = (xh + 3) & ~3u;
    yh = (yh + 3) & ~3u;

    float width_orig = (xh - xl) / 4.0f;
    float height_orig = (yh - yl) / 4.0f;
    float x0 = xl / 4.0f * SCREEN_SCALE;
    float y0 = yl / 4.0f * SCREEN_SCALE;
    float x1 = xh / 4.0f * SCREEN_SCALE;
    float y1 = yh / 4.0f * SCREEN_SCALE;
    float s0 = s / 32.0f;
    float t0 = t / 32.0f;
    float dsdx_f = dsdx / 1024.0f;
    float dtdy_f = dtdy / 1024.0f;
    float s1, t1;

    if (flip) {
        s1 = s0 + (height_orig * dsdx_f);
        t1 = t0 + (width_orig * dtdy_f);
    } else {
        s1 = s0 + (width_orig * dsdx_f);
        t1 = t0 + (height_orig * dtdy_f);
    }

    if (sScisActive) {
        /* Trim to the scissor (see sScisActive), moving s/t with the edges: s follows x
           and t follows y, or the other way round for a flipped rectangle. */
        float sx0 = (float)sPvrScisX1, sx1 = (float)sPvrScisX2, sy0 = (float)sPvrScisY1, sy1 = (float)sPvrScisY2;

        if (x1 <= sx0 || x0 >= sx1 || y1 <= sy0 || y0 >= sy1 || x1 <= x0 || y1 <= y0) {
            PROF_END(sPF_Draw2D);
            return;
        }
        if (x0 < sx0 || x1 > sx1 || y0 < sy0 || y1 > sy1) {
            float* hs = flip ? &t0 : &s0; /* texture coordinate along x */
            float* he = flip ? &t1 : &s1;
            float* vs = flip ? &s0 : &t0; /* along y */
            float* ve = flip ? &s1 : &t1;
            float dx = (*he - *hs) / (x1 - x0), dy = (*ve - *vs) / (y1 - y0);

            if (x0 < sx0) { *hs += (sx0 - x0) * dx; x0 = sx0; }
            if (x1 > sx1) { *he -= (x1 - sx1) * dx; x1 = sx1; }
            if (y0 < sy0) { *vs += (sy0 - y0) * dy; y0 = sy0; }
            if (y1 > sy1) { *ve -= (y1 - sy1) * dy; y1 = sy1; }
        }
    }

    /* Resolve texture for this tile (lazy or CI re-resolve) */
    if (sTiles[tile].texDirty) {
        gDcProdCaller = 2;
        resolve_tile_texture(tile);
    }
    if (sTiles[tile].fmt == G_IM_FMT_CI && sTiles[tile].texAddr != 0) {
        TextureCacheEntry* entry = get_texture(sTiles[tile].texAddr, sTiles[tile].fmt, sTiles[tile].siz,
                                      sTiles[tile].width, sTiles[tile].height, sTiles[tile].line,
                                      sTiles[tile].texCms, sTiles[tile].texCmt, sTiles[tile].palette, 0);
        if (entry != NULL)
            sTiles[tile].texture = entry;
    }

    TextureCacheEntry* texID = sTiles[tile].texture;
    if (!texID) texID = sCurrentboundTexture;
    if (!texID) { PROF_END(sPF_Draw2D); return; }

    /* Get UV scale for POW2 texture */
    float tex_u_scale, tex_v_scale;
    get_texture_uv_scale(texID, &tex_u_scale, &tex_v_scale);

    float tw = (sTiles[tile].width > 0) ? (float)sTiles[tile].width : (float)sCurrentTexWidth;
    float th = (sTiles[tile].height > 0) ? (float)sTiles[tile].height : (float)sCurrentTexHeight;
    if (tw < 1.0f) tw = 1.0f;
    if (th < 1.0f) th = 1.0f;

    /* Save raw s/t before tile offset subtraction (needed for tile 1 UVs) */
    float s0_raw = s0, t0_raw = t0, s1_raw = s1, t1_raw = t1;

    /* Subtract tile offset and normalize UVs */
    float uls_pix = (float)sTiles[tile].uls / 4.0f;
    float ult_pix = (float)sTiles[tile].ult / 4.0f;
    s0 -= uls_pix; s1 -= uls_pix;
    t0 -= ult_pix; t1 -= ult_pix;
    float u0 = (s0 / tw) * tex_u_scale;
    float u1 = (s1 / tw) * tex_u_scale;
    float v0_uv = (t0 / th) * tex_v_scale;
    float v1_uv = (t1 / th) * tex_v_scale;

    /* ---- Multi-texture 2-cycle path ----
       When the combiner references TEXEL1, we decompose the 2-cycle combiner
       into 3 additive passes using linear decomposition:
         Pass 1: TEX0 × combiner(TEX0=1, TEX1=0) — TEX0's contribution
         Pass 2: TEX1 × combiner(TEX0=0, TEX1=1) — TEX1's contribution
         Pass 3: flat   combiner(TEX0=0, TEX1=0) — constant offset (e.g. ENV)
       Pass 1 writes alpha (for masking); passes 2-3 use DESTALPHA to confine
       the effect to the mask/silhouette region established by TEX0's alpha. */
    if (sMultiTexEnabled && !sProdActive) {
        if (sTiles[1].texDirty) resolve_tile_texture(1);
        TextureCacheEntry* tex1 = sTiles[1].texture;
        if (tex1) {
            /* Compute multi-pass vertex colors using direct lerp approach.
               Instead of decomposing through the combiner (which crushes TEX1's
               contribution through the cycle 1 transform), we compute:
                 result = scale × lerp(TEX0, TEX1, f) + offset
               where scale = cycle1.a - cycle1.b, offset = cycle1.d, and
               f = cycle0's blend factor (ENV_ALPHA, PRIM_LOD_FRAC, etc).
               This gives visible fire/effect modulation between the textures. */

            /* Extract cycle 0 blend factor from c0 mux */
            float blend_f = 0.5f;
            switch (sCombinerState.c0) {
                case 10: blend_f = sPrimColor[3]; break;   /* PRIM_ALPHA */
                case 12: blend_f = sEnvColor[3]; break;    /* ENV_ALPHA */
                case 13: case 14: blend_f = sPrimLodFrac; break; /* LOD_FRAC / PRIM_LOD_FRAC */
                default: break;
            }

            /* Extract cycle 1 scale and offset.
               PASS2: a1=b1=c1=d1=0 → result = COMBINED (scale=1, offset=0)
               Lerp:  c1=0(COMBINED) → result = (a1-b1)*COMBINED + d1 */
            int c1_pass2 = (sCombinerState.a1 == 0 && sCombinerState.b1 == 0 &&
                            sCombinerState.c1 == 0 && sCombinerState.d1 == 0);
            float scale_rgb[3], offset_rgb[3];
            if (c1_pass2) {
                scale_rgb[0] = scale_rgb[1] = scale_rgb[2] = 1.0f;
                offset_rgb[0] = offset_rgb[1] = offset_rgb[2] = 0.0f;
            } else {
                float shade_w[4] = {1,1,1,1};
                float dummy[4] = {0,0,0,0};
                float a1v[4], b1v[4], d1v[4];
                get_cc_input_4bit(sCombinerState.a1, shade_w, dummy, a1v);
                get_cc_input_4bit(sCombinerState.b1, shade_w, dummy, b1v);
                get_cc_input_4bit(sCombinerState.d1, shade_w, dummy, d1v);
                for (int i = 0; i < 3; i++) {
                    scale_rgb[i] = a1v[i] - b1v[i];
                    if (scale_rgb[i] < 0.0f) scale_rgb[i] = 0.0f;
                    offset_rgb[i] = d1v[i];
                }
            }

            /* Get b0 value — the constant subtracted from TEX1 in cycle 0.
               Cycle 0: (TEX1 - b0) × f + TEX0 = TEX0 + TEX1×f - b0×f
               Since we can't subtract b0×f in the multi-pass, fold it into
               TEX0's weight: TEX0 × (1 - b0×f) instead of TEX0 × (1-f).
               This matches the N64 baseline brightness when TEX1=0. */
            float b0v[4];
            {
                float _sw[4] = {1,1,1,1}, _dm[4] = {0,0,0,0};
                get_cc_input_4bit(sCombinerState.b0, _sw, _dm, b0v);
            }

            /* Compute pass 1 alpha from combiner (TEX0=1 contribution) */
            float alpha_tmp[4];
            {
                float _sw[4] = {1,1,1,1};
                sTexSubst0 = 1.0f; sTexSubst1 = 0.0f; sCcColorVer++;
                get_combiner_color(_sw, alpha_tmp);
                sTexSubst0 = 1.0f; sTexSubst1 = 1.0f; sCcColorVer++;
            }
            float pass1_alpha = alpha_tmp[3];

            /* Pass 1 vtx: scale × (1 - b0×f) per channel — brighter baseline
               Pass 2 vtx: scale × f — fire contribution
               Pass 3 vtx: offset (ENV constant) */
            float p1_rgb[3], p2_rgb[3];
            for (int i = 0; i < 3; i++) {
                float p1f = 1.0f - b0v[i] * blend_f;
                if (p1f < 0.0f) p1f = 0.0f;
                p1_rgb[i] = scale_rgb[i] * p1f;
                p2_rgb[i] = scale_rgb[i] * blend_f;
            }

            u8 p1a = (u8)(pass1_alpha * 255.0f);
            u32 argb_p1 = (p1a << 24) |
                          ((u8)(p1_rgb[0] * 255.0f) << 16) |
                          ((u8)(p1_rgb[1] * 255.0f) << 8) |
                          (u8)(p1_rgb[2] * 255.0f);

            u32 argb_p2 = (0xFF << 24) |
                          ((u8)(p2_rgb[0] * 255.0f) << 16) |
                          ((u8)(p2_rgb[1] * 255.0f) << 8) |
                          (u8)(p2_rgb[2] * 255.0f);

            u8 p3r = (u8)(offset_rgb[0] * 255.0f);
            u8 p3g = (u8)(offset_rgb[1] * 255.0f);
            u8 p3b = (u8)(offset_rgb[2] * 255.0f);
            u32 argb_p3 = (0xFF << 24) | (p3r << 16) | (p3g << 8) | p3b;

            s2DDepth += OVERLAY_Z_STEP;
            float z = s2DDepth * 1e6f;

            /* When the OP list is open (menus: the N64-logo sparkle screen
               draws this in POLY_OPA), the FB-alpha passes below are
               meaningless -- OP ignores blending. Defer all four passes to the
               TR buffer, all-or-nothing (a split pass chain composes wrong),
               each staggered in z so TR autosort cannot reorder them
               (equal-z autosort order is undefined; see the far-pin rule). */
            int defer_mt = (sPvrCurrentList == PVR_LIST_OP_POLY);
            if (defer_mt && (sTrBatchCount + 4 > MAX_TR_BATCHES || sTrVertCount + 24 > MAX_TR_VERTS))
                defer_mt = 0;   /* fall back live (pre-existing OP look) */
            #define MT_PASS_Z(k) (z + (float)(k) * (OVERLAY_Z_STEP * 1e6f * 0.2f))

            /* --- Pass 0: Clear FB alpha in texrect region ---
               Render white quad with alpha=0, blend DESTCOLOR/ZERO.
               result = (1,1,1,0) x dst = (dst.r, dst.g, dst.b, 0)
               This preserves the existing color (3D logo etc) but zeros
               the alpha channel so DESTALPHA masking in passes 2-3 works
               regardless of what prior rendering wrote to FB alpha. */
            {
                pvr_poly_cxt_t cxt;
                pvr_poly_cxt_col(&cxt, defer_mt ? PVR_LIST_TR_POLY : sPvrCurrentList);
                cxt.gen.culling = PVR_CULLING_NONE;
                cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
                cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
                cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
                cxt.blend.src = PVR_BLEND_DESTCOLOR;
                cxt.blend.dst = PVR_BLEND_ZERO;
                pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
                pvr_poly_compile(&hdr, &cxt);
                if (defer_mt) {
                    tr_defer_quad_2d(&hdr, x0, y0, x1, y1, MT_PASS_Z(0),
                                     0.0f, 0.0f, 0.0f, 0.0f, 0x00FFFFFF);
                } else {
                    SHZ_PREFETCH(&hdr);
                    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
                    sPvrFrameBytes += 32;
                    float vx[4] = {x0, x1, x0, x1};
                    float vy[4] = {y0, y0, y1, y1};
                    for (int i = 0; i < 4; i++) {
                        pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                        vert->flags = (i == 3) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                        vert->x = vx[i]; vert->y = vy[i]; vert->z = z;
                        vert->u = 0; vert->v = 0;
                        vert->argb = 0x00FFFFFF; /* white color, zero alpha */
                        vert->oargb = 0;
                        pvr_dr_commit(vert);
                    }
                    sPvrFrameBytes += 4 * 32;
                }
            }

            /* --- Pass 1: TEX0 (alpha-blended, establishes alpha mask) --- */
            {
                int ptw0 = texID->pow2Info.padded_w;
                int pth0 = texID->pow2Info.padded_h;
                u32 pfmt0 = pvr_tex_fmt_for(texID->fmt, texID->siz);
                pvr_poly_cxt_t cxt;
                pvr_poly_cxt_txr(&cxt, defer_mt ? PVR_LIST_TR_POLY : sPvrCurrentList,
                                  pfmt0,// | PVR_TXRFMT_NONTWIDDLED,
                                  ptw0, pth0, texID->id, pvr_tex_filter());
                cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
                { u32 cms = sTiles[tile].cms, cmt = sTiles[tile].cmt;
                  int uvc = 0, uvf = 0;
                  if (cms & 2) uvc |= PVR_UVCLAMP_U;
                  if (cmt & 2) uvc |= PVR_UVCLAMP_V;
                  if (cms & 1) uvf |= PVR_UVFLIP_U;
                  if (cmt & 1) uvf |= PVR_UVFLIP_V;
                  cxt.txr.uv_clamp = uvc; cxt.txr.uv_flip = uvf; }
                cxt.gen.culling = PVR_CULLING_NONE;
                cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
                cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
                cxt.depth.write = PVR_DEPTHWRITE_ENABLE;
                cxt.blend.src = PVR_BLEND_SRCALPHA;
                cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
                cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
                pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
                pvr_poly_compile(&hdr, &cxt);
                if (defer_mt) {
                    tr_defer_quad_2d(&hdr, x0, y0, x1, y1, MT_PASS_Z(1),
                                     u0, v0_uv, u1, v1_uv, argb_p1);
                } else {
                    SHZ_PREFETCH(&hdr);
                    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
                    sPvrFrameBytes += 32;
                    pvr_submit_quad_tex(x0, y0, x1, y1, z, u0, v0_uv, u1, v1_uv, argb_p1, flip);
                }
            }

            /* --- Pass 2: TEX1 (masked by FB alpha via DESTALPHA) --- */
            {
                /* Tile 1 UV computation */
                float uls1_pix = sTiles[1].uls / 4.0f;
                float ult1_pix = sTiles[1].ult / 4.0f;
                int shifts1 = sTiles[1].shifts;
                int shiftt1 = sTiles[1].shiftt;
                float u_sh1 = 1.0f, v_sh1 = 1.0f;
                if (shifts1 > 0 && shifts1 < 11)
                    u_sh1 = 1.0f / (float)(1 << shifts1);
                else if (shifts1 >= 11)
                    u_sh1 = (float)(1 << (16 - shifts1));
                if (shiftt1 > 0 && shiftt1 < 11)
                    v_sh1 = 1.0f / (float)(1 << shiftt1);
                else if (shiftt1 >= 11)
                    v_sh1 = (float)(1 << (16 - shiftt1));

                float tw1 = sTiles[1].width > 0 ? (float)sTiles[1].width : 32.0f;
                float th1 = sTiles[1].height > 0 ? (float)sTiles[1].height : 32.0f;
                float t1us, t1vs;
                get_texture_uv_scale(tex1, &t1us, &t1vs);

                float st0 = (s0_raw - uls1_pix) * u_sh1;
                float st1 = (s1_raw - uls1_pix) * u_sh1;
                float tt0 = (t0_raw - ult1_pix) * v_sh1;
                float tt1 = (t1_raw - ult1_pix) * v_sh1;
                float ut0 = (st0 / tw1) * t1us;
                float ut1 = (st1 / tw1) * t1us;
                float vt0 = (tt0 / th1) * t1vs;
                float vt1 = (tt1 / th1) * t1vs;

                int ptw1 = tex1->pow2Info.padded_w;
                int pth1 = tex1->pow2Info.padded_h;
                u32 pfmt1 = pvr_tex_fmt_for(tex1->fmt, tex1->siz);
                pvr_poly_cxt_t cxt;
                pvr_poly_cxt_txr(&cxt, defer_mt ? PVR_LIST_TR_POLY : sPvrCurrentList,
                                  pfmt1,// | PVR_TXRFMT_NONTWIDDLED,
                                  ptw1, pth1, tex1->id, pvr_tex_filter());
                cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
                { u32 cms = sTiles[1].cms, cmt = sTiles[1].cmt;
                  int uvc = 0, uvf = 0;
                  if (cms & 2) uvc |= PVR_UVCLAMP_U;
                  if (cmt & 2) uvc |= PVR_UVCLAMP_V;
                  if (cms & 1) uvf |= PVR_UVFLIP_U;
                  if (cmt & 1) uvf |= PVR_UVFLIP_V;
                  cxt.txr.uv_clamp = uvc; cxt.txr.uv_flip = uvf; }
                cxt.gen.culling = PVR_CULLING_NONE;
                cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
                cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
                cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
                cxt.blend.src = PVR_BLEND_DESTALPHA;
                cxt.blend.dst = PVR_BLEND_ONE;
                cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
                pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
                pvr_poly_compile(&hdr, &cxt);
                if (defer_mt) {
                    tr_defer_quad_2d(&hdr, x0, y0, x1, y1, MT_PASS_Z(2),
                                     ut0, vt0, ut1, vt1, argb_p2);
                } else {
                    SHZ_PREFETCH(&hdr);
                    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
                    sPvrFrameBytes += 32;
                    pvr_submit_quad_tex(x0, y0, x1, y1, z, ut0, vt0, ut1, vt1, argb_p2, flip);
                }
            }

            /* --- Pass 3: Constant offset (masked by FB alpha) --- */
            {
                if (argb_p3 & 0x00FFFFFF) {
                    pvr_poly_cxt_t cxt;
                    pvr_poly_cxt_col(&cxt, defer_mt ? PVR_LIST_TR_POLY : sPvrCurrentList);
                    cxt.gen.culling = PVR_CULLING_NONE;
                    cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
                    cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
                    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
                    cxt.blend.src = PVR_BLEND_DESTALPHA;
                    cxt.blend.dst = PVR_BLEND_ONE;
                    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
                    pvr_poly_compile(&hdr, &cxt);
                    if (defer_mt) {
                        tr_defer_quad_2d(&hdr, x0, y0, x1, y1, MT_PASS_Z(3),
                                         0.0f, 0.0f, 0.0f, 0.0f, argb_p3);
                    } else {
                        SHZ_PREFETCH(&hdr);
                        shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
                        sPvrFrameBytes += 32;
                        float vx[4] = {x0, x1, x0, x1};
                        float vy[4] = {y0, y0, y1, y1};
                        for (int i = 0; i < 4; i++) {
                            pvr_vertex_t *vert = (pvr_vertex_t *)pvr_dr_target(sDrState);
                            vert->flags = (i == 3) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                            vert->x = vx[i]; vert->y = vy[i]; vert->z = z;
                            vert->u = 0; vert->v = 0;
                            vert->argb = argb_p3; vert->oargb = 0;
                            pvr_dr_commit(vert);
                        }
                        sPvrFrameBytes += 4 * 32;
                    }
                }
            }
            #undef MT_PASS_Z

            sPvrNeedHeader = 1;
            PROF_END(sPF_Draw2D);
            return;
        }
        /* tex1 not available — fall through to single-texture path */
    }

    /* Evaluate full 2-cycle combiner to determine vertex modulation color.
       Texrects have no vertex shading so shade = white.
       TEXEL0/TEXEL1 evaluate to sTexSubst (default 1.0), so the result
       is the color the texture should be multiplied by. */
    float shade_w[4] = { 1, 1, 1, 1 };
    float cc_out[4];
    get_combiner_color(shade_w, cc_out);
    u8 cr = (u8)(cc_out[0] * 255.0f);
    u8 cg = (u8)(cc_out[1] * 255.0f);
    u8 cb = (u8)(cc_out[2] * 255.0f);
    u8 ca = (u8)(cc_out[3] * 255.0f);
    u32 argb = vismono_argb((ca << 24) | (cr << 16) | (cg << 8) | cb);
    /* The combiner's last term when it goes through the offset colour (sDoAdd: ENV or PRIM,
       added after texturing). get_combiner_color leaves it out of the colour above for the
       offset to add, as triangles do; a texrect without it lost the term. The life hearts,
       (PRIM - ENV) * TEXEL0 + ENV, drew as TEXEL0 * (PRIM - ENV): darker, pure red, black
       outlines instead of the N64's muted red with ENV-coloured ones. */
    u32 oargb = 0;
    {
        const float* add = (sDoAdd == 1 || sDoAdd == 2) ? sEnvColor : (sDoAdd == 3 || sDoAdd == 6) ? sPrimColor : NULL;

        if (add != NULL) {
            oargb = 0xFF000000u | ((u32)(u8)(add[0] * 255.0f) << 16) | ((u32)(u8)(add[1] * 255.0f) << 8) |
                    (u32)(u8)(add[2] * 255.0f);
        } else if (sDoAdd == 10) {
            oargb = 0xFFFF0000u;
        }
        if ((oargb & 0x00FFFFFFu) == 0) {
            oargb = 0; /* adds nothing (a black ENV: message text) */
        } else {
            oargb = vismono_argb(oargb);
        }
    }
#ifdef DC_MAGIC_TRACE
    if (x1 > 56.0f && x0 < 140.0f && y1 > 72.0f && y0 < 90.0f && (sDbgFrameNo % 60) == 0)
        printf("MAGICTRACE z %.4f defer %d list %d rect %.0f,%.0f-%.0f,%.0f f%u argb %08X blend %d at %d mt %d prod %d rec %d/%d texfmt %d/%d id %p cm %08X%08X oml %08X\n",
               (double)s2DDepth, (sPvrCurrentList == PVR_LIST_OP_POLY) && (sAlphaTestEnabled || sBlendingEnabled), (int)sPvrCurrentList, x0, y0, x1, y1, (unsigned)sDbgFrameNo, (unsigned)argb, sBlendingEnabled, sAlphaTestEnabled, sMultiTexEnabled,
               sProdActive, sRecolorActive, sRecolorMode, texID->fmt, texID->siz, (void*)texID,
               (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode, (unsigned)sOtherModeL);
#endif

    /* Lens of Truth passes: prim-depth 0 + G_ZS_PRIM on a mirrored I8 texrect.
       Z_UPD variants ARM the circle modifier volume (+ draw the red shroud in
       SHOW rooms); the Z-less variant is the HIDE rooms' tint overlay. Drawn
       here with the baked 128x128 window texture and true texel-space UVs
       (PVR clamp = N64 tile clamp). */
    if ((sOtherModeL & G_ZS_PRIM) && sPrimDepthZ == 0 &&
        sTiles[tile].fmt == G_IM_FMT_I && sTiles[tile].siz == G_IM_SIZ_8b &&
        (sTiles[tile].cms & 1) && sTiles[tile].masks == 6) {
        float lu0 = (s0_raw - uls_pix) * (1.0f / 128.0f);
        float lu1 = (s1_raw - uls_pix) * (1.0f / 128.0f);
        float lv0 = (t0_raw - ult_pix) * (1.0f / 128.0f);
        float lv1 = (t1_raw - ult_pix) * (1.0f / 128.0f);
        if (sOtherModeL & Z_UPD) {
            int preserves_color = (((sOtherModeL >> 26) & 3) == G_BL_0) &&
                                  (((sOtherModeL >> 22) & 3) == G_BL_CLR_MEM);
            /* Arm the circle for the modifier volume: screen position of the
               128-texel window from the UV mapping, radius from the bake. */
            if (lens_visible_tex(sTiles[tile].texAddr) != NULL && lu1 != lu0 && lv1 != lv0) {
                float wx0 = x0 + (0.0f - lu0) * (x1 - x0) / (lu1 - lu0);
                float wx1 = x0 + (1.0f - lu0) * (x1 - x0) / (lu1 - lu0);
                float wy0 = y0 + (0.0f - lv0) * (y1 - y0) / (lv1 - lv0);
                float wy1 = y0 + (1.0f - lv0) * (y1 - y0) / (lv1 - lv0);
                sLensCx = 0.5f * (wx0 + wx1);
                sLensCy = 0.5f * (wy0 + wy1);
                sLensRx = (wx1 - wx0) * (sLensRadTex / 128.0f);
                sLensRy = (wy1 - wy0) * (sLensRadTex / 128.0f);
                sLensShow = !preserves_color;
                sLensMaskSeen = 1;
            }
            if (preserves_color) {   /* depth-only on N64: nothing visible here */
                sPvrNeedHeader = 1;
                PROF_END(sPF_Draw2D);
                return;
            }
        }
        lens_draw_visible(x0, y0, x1, y1, lu0, lv0, lu1, lv1, argb, sTiles[tile].texAddr);
        PROF_END(sPF_Draw2D);
        return;
    }

    /* Build one-off textured header for 2D overlay.
       Each texrect gets an incrementing Z (s2DDepth) so PVR's
       tile-based renderer resolves overlapping 2D draws in the
       correct back-to-front order. */
    int ptw = texID->pow2Info.padded_w;
    int pth = texID->pow2Info.padded_h;
    u32 pfmt = pvr_tex_fmt_for(texID->fmt, texID->siz);
    pvr_poly_cxt_t cxt;
    int defer2d = (sPvrCurrentList == PVR_LIST_OP_POLY) && (sAlphaTestEnabled || sBlendingEnabled);
    pvr_poly_cxt_txr(&cxt, defer2d ? PVR_LIST_TR_POLY : sPvrCurrentList,
                      pfmt,// | PVR_TXRFMT_NONTWIDDLED,
                      ptw, pth,
                      texID->id,
                      pvr_tex_filter());
    /* Use REPLACE when combiner says texture is unmodulated (white vertex),
       MODULATEALPHA otherwise to multiply texture by the combiner color. */
    cxt.txr.env = (argb == 0xFFFFFFFF && oargb == 0) ? PVR_TXRENV_REPLACE : PVR_TXRENV_MODULATEALPHA;
    cxt.gen.specular = (oargb != 0) ? PVR_SPECULAR_ENABLE : PVR_SPECULAR_DISABLE;
    /* Set UV clamp/flip from the tile's wrap modes (health/magic bars need this) */
    {
        u32 cms = sTiles[tile].cms;
        u32 cmt = sTiles[tile].cmt;
        int uv_clamp = 0;
        int uv_flip = 0;
        if (cms & 2) uv_clamp |= PVR_UVCLAMP_U;
        if (cmt & 2) uv_clamp |= PVR_UVCLAMP_V;
        if (cms & 1) uv_flip  |= PVR_UVFLIP_U;
        if (cmt & 1) uv_flip  |= PVR_UVFLIP_V;
        /* A rect that shows the tile once, without repeating it, clamps: the N64 samples
           texrects at whole texels, but drawn at 2x with bilinear filtering the edge pixels
           blend half a texel past the tile, and with WRAP that is the opposite edge. Big
           title cards (ODOLWA, TWINMOLD) are drawn as 32-row strips with WRAP: a dark line
           ran through the middle of the name. */
        if (!(cms & 1) && fminf(s0, s1) >= -0.01f && fmaxf(s0, s1) <= tw + 0.01f) uv_clamp |= PVR_UVCLAMP_U;
        if (!(cmt & 1) && fminf(t0, t1) >= -0.01f && fmaxf(t0, t1) <= th + 0.01f) uv_clamp |= PVR_UVCLAMP_V;
        cxt.txr.uv_clamp = uv_clamp;
        cxt.txr.uv_flip = uv_flip;
    }
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
    cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
    cxt.depth.write = PVR_DEPTHWRITE_ENABLE;
    if (sAlphaTestEnabled || sBlendingEnabled) {
        cxt.blend.src = PVR_BLEND_SRCALPHA;
        cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
        cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
    }
    /* Combined alpha that never reads TEXEL0/1 (e.g. the magic meter fill:
       alpha = PRIMITIVE over an I4 texture) ignores texel alpha on the N64.
       MODULATEALPHA would multiply it in and let the meter frame show through
       (pale green bar). */
    if (!sCombinerState.alpha_uses_texture)
        cxt.txr.alpha = PVR_TXRALPHA_DISABLE;
#ifdef DC_PIXEL_TRACE
    {
#ifdef DC_TEST_FREEZE_AT
        extern u32 gDcTestPlayFrames;
        const int now = (gDcTestPlayFrames == DC_TEST_FREEZE_AT + 20);
#else
        const int now = (sDbgFrameNo == 200);
#endif
        if (now && DC_PX >= x0 && DC_PX < x1 && DC_PY >= y0 && DC_PY < y1)
            printf("PIXRECT omh %08X oml %08X cm %08X%08X list %d defer %d at %d blend %d argb %08X fmt %d/%d pfmt %08X "
                   "txralpha %d env %d tlut %d\n", (unsigned)sOtherModeH, (unsigned)sOtherModeL,
                   (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode, sPvrCurrentList, defer2d, sAlphaTestEnabled,
                   sBlendingEnabled, (unsigned)argb, texID->fmt, texID->siz, (unsigned)pfmt, cxt.txr.alpha, cxt.txr.env,
                   sTlutType);
    }
#endif
    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
    pvr_poly_compile(&hdr, &cxt);
    s2DDepth += OVERLAY_Z_STEP;
    float rz = s2DDepth * 1e6f;
#ifndef DC_STARS_ON_TOP
    if (defer2d && sStarBracket) {
        /* Night-sky stars (z_kankyo.c brackets them with 'STR1'/'STR0'): blended texrects
           with no depth test, patched in right after the skybox. The N64 draws them there and
           the world paints over them; deferred to the TR list at the 2D band they were drawn
           over everything (stars across Link, the moon, the clock tower, the title-screen
           mask). Like the translucent fills (handle_fillrect): just in front of the nearest
           depth drawn so far (the sky), depth-tested, so the world covers them. */
        if (sFrameMaxZ > 0.0f) {
            rz = sFrameMaxZ * (1.0f + 1.0f / 256.0f);
        } else {
            if (sSkyZ < 1.0e-5f) sSkyZ *= 1.0f + 1.0f / 4096.0f;
            rz = sSkyZ;
        }
    }
#endif
    sQuadOargb = oargb;
    if (defer2d) {
        if (tr_defer_quad_2d(&hdr, x0, y0, x1, y1, rz,
                             u0, v0_uv, u1, v1_uv, argb)) {
            sQuadOargb = 0;
            PROF_END(sPF_Draw2D);
            return;
        }
        /* Buffer full -> live fallback. The header was compiled for the TR
           list; submitting it into the open OP list hard-locks the TA.
           Recompile for the live list first. */
        cxt.list_type = sPvrCurrentList;
        pvr_poly_compile(&hdr, &cxt);
    }
    SHZ_PREFETCH(&hdr);
    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
    sPvrFrameBytes += 32;
    pvr_submit_quad_tex(x0, y0, x1, y1, rz, u0, v0_uv, u1, v1_uv, argb, flip);
    sQuadOargb = 0;
    PROF_END(sPF_Draw2D);
}





static void handle_mtx(u32 w0, u32 w1) {
    PROF_BEGIN(sPF_Mtx);
    Mtx* mtx = (Mtx*)pc_resolve_addr(w1);
    u8 params = w0 & 0xFF;
    int push = !(params & G_MTX_PUSH);
    int load = (params & G_MTX_LOAD);
    int proj = (params & G_MTX_PROJECTION);
    if (!mtx) {
        PROF_END(sPF_Mtx);
        return;
    }

    if (proj) {
        if (load) {
            memcpy(rsp.P_matrix, mtx->m, sizeof(rsp.P_matrix));
            /* Decide ortho vs perspective ONLY from the raw loaded matrix.
               Ortho: [3][3]==1, [2][3]==0; Perspective: [3][3]==0, [2][3]==-1.
               Never re-derive it after a MUL: the game multiplies the viewing
               (lookAt) matrix into projection, after which [2][3] becomes
               -viewing[2][2] = the camera's forward-z. Looking straight along
               X makes that exactly 0 -> perspective scenes got flagged ortho
               and dumped on the 2D depth path (pause side faces over the UI
               labels; the whole world flattening outside Hyrule Castle). */
            sIsOrtho = (mtx->m[2][3] == 0.0f);
        } else {
            mtx_mul(rsp.P_matrix, mtx->m, rsp.P_matrix);
        }
    } else {
        if (push && rsp.modelview_stack_size < 18) {
            memcpy(rsp.modelview_stack[rsp.modelview_stack_size], rsp.modelview_stack[rsp.modelview_stack_size - 1],
                   sizeof(rsp.modelview_stack[0]));
            rsp.modelview_stack_size++;
        }
        if (load)
            memcpy(rsp.modelview_stack[rsp.modelview_stack_size - 1], mtx->m, sizeof(rsp.modelview_stack[0]));
        else
            mtx_mul(rsp.modelview_stack[rsp.modelview_stack_size - 1], mtx->m,
                    rsp.modelview_stack[rsp.modelview_stack_size - 1]);
    }
    recalc_MP();
    PROF_END(sPF_Mtx);
}

static void handle_popmtx(u32 w1) {
    PROF_BEGIN(sPF_Mtx);
    int count = w1 >> 6;
    while (count-- > 0 && rsp.modelview_stack_size > 1)
        rsp.modelview_stack_size--;
    recalc_MP();
    PROF_END(sPF_Mtx);
}

#define recip64k 0.00001526f
static void handle_vtx(u32 w0, u32 w1) {
    PROF_BEGIN(sPF_Vtx);
    int n = (w0 >> 12) & 0xFF;
    int v0 = ((w0 >> 1) & 0x7F) - n;
    Vtx* src = (Vtx*)pc_resolve_addr(w1);
    if (!src || v0 < 0 || v0 + n > UCODE_MAX_VERTS) {
        if (src && v0 + n > UCODE_MAX_VERTS) {
            static u32 sVtxOverLogged;
            if (sVtxOverLogged < 16) { sVtxOverLogged++; printf("VTX_OVER: v0=%d n=%d > %d\n", v0, n, UCODE_MAX_VERTS); }
        }
        PROF_END(sPF_Vtx);
        return;
    }

    int lightingEnabled = (sGeometryMode & G_LIGHTING) != 0;
    if (lightingEnabled) PROF_CAND_WHY(WHY_LIGHT);
    sDbgVtxIn += n;
    int texgen = lightingEnabled && (sGeometryMode & G_TEXTURE_GEN);

    if (lightingEnabled) {
        if (sLightMtxDirty) build_light_matrices();
#ifdef DC_BOOT_TRACE
        {
            static int sLitLogFrame = -1, sLitLogged = 0;

            if ((sFrameCount % 60) == 0) {
                if (sLitLogFrame != sFrameCount) {
                    sLitLogFrame = sFrameCount;
                    sLitLogged = 0;
                }
                if (sLitLogged++ < 12) {
                    printf("LIGHTTRACE f%d nl %d amb %.2f %.2f %.2f l0 %.2f %.2f %.2f dir %.2f %.2f %.2f coeff0 %.4f %.4f %.4f geo %08X\n",
                           sFrameCount, sNumLights, sAmbient.r, sAmbient.g, sAmbient.b, sLights[0].r, sLights[0].g,
                           sLights[0].b, sLights[0].dir[0], sLights[0].dir[1], sLights[0].dir[2], sCoeffMtx[0][0],
                           sCoeffMtx[1][0], sCoeffMtx[2][0], (unsigned)sGeometryMode);
                }
            }
        }
#endif
        if (sNumLights > 7) {
            static u32 sWarnMoreLights = 0;
            if ((sWarnMoreLights++ & 0x1FF) == 0)
                printf("matrix-lighting: scene requested %d directionals (>7 unsupported, extras ignored)\n", sNumLights);
        }
    }

    /* Pass 1: position / fog / clip codes / screen / non-lit color / base UV.
       (XMTRX = MP for the perspective transform.) */
    shz_xmtrx_load_4x4((const float*)rsp.MP_matrix);
    /* Pause-menu page CONTENTS get a real offset along the page's own normal
       (page-local +z, toward the camera) so they sit geometrically in front of
       their face. Adjacent cube faces are perpendicular, so this moves contents
       PARALLEL to the neighboring face and they can never show through it —
       unlike a depth-space margin, which bled through along the shared edge. */
    float menuZOff = (sPauseMenuNear && sMenuContent) ? MENU_CONTENT_ZOFF : 0.0f;
    const int fogOn = (sGeometryMode & G_FOG) != 0;
    const float fogMul = (float)sFogMul, fogOfs = (float)sFogOfs;
    /* Locals, not globals: the loop stores floats through pointers, so the compiler would
       otherwise reload every global float per vertex in case a store aliased it. */
    const float vsx = sViewportScaleX * SCREEN_SCALE, vtx = sViewportTransX * SCREEN_SCALE;
    const float vsy = -sViewportScaleY * SCREEN_SCALE, vty = sViewportTransY * SCREEN_SCALE;
    /* G_TP_NONE (texture perspective off): the RDP uses the RSP's S*W, T*W without the
       divide, which comes out at half scale (GLideN64 does the same *0.5). The sun
       (gSunDL under SETUPDL_54) depends on it: its I4 64x64 image is loaded as I8 64x32
       strips, and only the halved UVs pick out one sun -- without it the DC drew two
       half-suns per strip plus the next texture's bytes. -DDC_TP_NONE_HALF=0 turns it off. */
#ifndef DC_TP_NONE_HALF
#define DC_TP_NONE_HALF 1
#endif
    const float tpScale = (DC_TP_NONE_HALF && !(sOtherModeH & (1u << G_MDSFT_TEXTPERSP))) ? 0.5f : 1.0f;
    const float tss = rsp.texture_scale_s * recip64k * tpScale, tst = rsp.texture_scale_t * recip64k * tpScale;
    const int nearReject = !sIsOrtho; /* see `behind` below */
    for (int i = 0; i < n; i++) {
        Vtx_t* v = &src[i].v;
        LoadedVertex* d = &sVertexBuffer[v0 + i];

#ifndef DC_NO_VTX_PREFETCH
        /* the game's vertices come from main RAM, mostly not in the cache (a quarter of this
           function's data-cache misses): fetch the next 32-byte line (two vertices) ahead */
        if (!(i & 1) && i + 2 < n) SHZ_PREFETCH(&src[i + 2]);
#endif
        sEVC[v0 + i].key = 0;
        shz_vec3_t pos = shz_vec3_init((float)v->ob[0], (float)v->ob[1], (float)v->ob[2] + menuZOff);
        shz_vec4_t clip = shz_xmtrx_transform_vec4(shz_vec3_vec4(pos, 1.0f));
        /* 1/w (FSRRA) for the projection below. Fog keeps a true divide: it scales z/w by
           sFogMul (thousands in fogged areas), which magnifies FSRRA's approximation into
           fog jumps that flicker across walls and floors as the camera moves (seen on real
           hardware; Flycast computes FSRRA exactly). */
        float iw = (clip.w >= NEAR_PLANE) ? shz_invf_fsrra(clip.w) : 0.0f;
        if (fogOn) {
            float w = clip.w, z = clip.z, fog;
            if (z < -w) {
                fog = 0.0f;
            } else {
                fog = fogMul * (z / w) + fogOfs;
                if (fog > 255.0f) fog = 255.0f;
                fog = (fog >= 0.0f) ? fog : 0.0f;
            }
            d->fog = (u8)fog;
        } else {
            d->fog = 0;
        }
        int idx = v0 + i;
        sClipSpace[idx][0] = clip.x;
        sClipSpace[idx][1] = clip.y;
        sClipSpace[idx][2] = clip.z;
        sClipSpace[idx][3] = clip.w;

        uint8_t cr = 0;
        if (clip.w < 0.0f)  cr |= 0x40;
        if (clip.z > clip.w)  cr |= 0x20;
        if (clip.z < -clip.w) cr |= 0x10;
        if (clip.y > clip.w)  cr |= 0x08;
        if (clip.y < -clip.w) cr |= 0x04;
        if (clip.x > clip.w)  cr |= 0x02;
        if (clip.x < -clip.w) cr |= 0x01;
        sVertexClipCodes[idx] = cr;

        if (clip.w >= NEAR_PLANE) {
            d->screen_x = clip.x * iw * vsx + vtx;
            d->screen_y = clip.y * iw * vsy + vty;
            d->inv_w = iw;
            /* In front of the camera but nearer than the near plane (z < -w): the RSP
               clips these. Unclipped they project to enormous coordinates with near-camera
               depth, and a wall or floor close to the camera covered the whole screen
               (the Lost Woods intro went black). Not for ortho projections: w is 1 there, so
               nothing blows up, and MM's microcode (F3DZEX2 NoN) does not near-clip. The
               HUD's ortho view keeps the near/far planes (10, 60) the A button's perspective
               view set, which puts z = 0 quads at z = -1.4w: every three-day clock quad (sun,
               moon, hour numbers, minute star) was dropped. */
            d->behind = DC_NEARCLIP_ON && nearReject && (clip.z < -clip.w);
            /* Far outside the screen (|x| or |y| beyond CLIP_GUARD times the viewport): the
               RSP clips such triangles; left as they are, they reach the PVR with coordinates
               of +-10^5 and can cover the screen (the Lost Woods intro canopy). */
            d->guard = (fabsf(clip.x) > CLIP_GUARD * clip.w) || (fabsf(clip.y) > CLIP_GUARD * clip.w);
        } else {
            d->screen_x = 0; d->screen_y = 0; d->inv_w = 0; d->behind = 1; d->guard = 0;
        }
#ifdef DC_REGION_TRACE
        if (sDbgFrameNo == 200 && !d->behind && d->screen_x > DC_RT_X0 && d->screen_x < DC_RT_X1 &&
            d->screen_y > DC_RT_Y0 && d->screen_y < DC_RT_Y1) {
            static u32 sRtSeen[64];
            static int sRtN;
            u32 k = (u32)(sCombineMode >> 32) * 31u ^ (u32)sCombineMode ^ (u32)sTiles[0].texAddr * 7u ^ sOtherModeL;
            int seen = 0;

            for (int q = 0; q < sRtN; q++) seen |= sRtSeen[q] == k;
            if (!seen && sRtN < 64) {
                sRtSeen[sRtN++] = k;
                printf("REGION f%u cm %08X%08X oml %08X geo %08X t0 %08X %d/%d t1 %08X prim %02X%02X%02X%02X env %02X%02X%02X%02X lod %.2f dl %08X cn %02X%02X%02X%02X\n",
                       (unsigned)sDbgFrameNo, (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode, (unsigned)sOtherModeL,
                       (unsigned)sGeometryMode, (unsigned)sTiles[0].texAddr, sTiles[0].fmt, sTiles[0].siz,
                       (unsigned)sTiles[1].texAddr, (int)(sPrimColor[0] * 255), (int)(sPrimColor[1] * 255),
                       (int)(sPrimColor[2] * 255), (int)(sPrimColor[3] * 255), (int)(sEnvColor[0] * 255),
                       (int)(sEnvColor[1] * 255), (int)(sEnvColor[2] * 255), (int)(sEnvColor[3] * 255),
                       (double)sPrimLodFrac, (unsigned)w1, v->cn[0], v->cn[1], v->cn[2], v->cn[3]);
                if (sGeometryMode & G_LIGHTING)
                    printf("REGIONLIGHT nl %d amb %.3f %.3f %.3f l0 %.3f %.3f %.3f d %.2f %.2f %.2f l1 %.3f %.3f %.3f d %.2f %.2f %.2f\n",
                           sNumLights, sAmbient.r, sAmbient.g, sAmbient.b, sLights[0].r, sLights[0].g, sLights[0].b,
                           sLights[0].dir[0], sLights[0].dir[1], sLights[0].dir[2], sLights[1].r, sLights[1].g,
                           sLights[1].b, sLights[1].dir[0], sLights[1].dir[1], sLights[1].dir[2]);
            }
        }
#endif

        if (!lightingEnabled) {
            d->color.r = v->cn[0];
            d->color.g = v->cn[1];
            d->color.b = v->cn[2];
        }
        d->color.a = fogOn ? (u8)(255 - d->fog) : v->cn[3];

        /* base UV (texgen overwrites below for lit env-mapped surfaces) */
        d->u = v->tc[0] * tss;
        d->v = v->tc[1] * tst;
    }

#ifdef DC_TEST_NOLIGHT /* test only: no lighting passes (wrong colours), to time them */
    lightingEnabled = 0;
#endif
    if (lightingEnabled) {
        /* Pass 2: per-light intensities. XMTRX = COEFF; FTRV(raw s8 normal)_i = cos_i. */
        shz_xmtrx_load_3x3((const shz_mat3x3_t*)sCoeffMtx);
        for (int i = 0; i < n; i++) {
            Vtx_t* v = &src[i].v;
            shz_vec3_t it = shz_xmtrx_transform_vec3(
                shz_vec3_init((float)(s8)v->cn[0], (float)(s8)v->cn[1], (float)(s8)v->cn[2]));
            sLightInten[i].x = (it.x > 0.0f) ? it.x : 0.0f;
            sLightInten[i].y = (it.y > 0.0f) ? it.y : 0.0f;
            sLightInten[i].z = (it.z > 0.0f) ? it.z : 0.0f;
            sLightInten[i].w = 1.0f;   /* drives the ambient term in pass 3 */
        }

        if (sNumLights <= 3) {
            /* Fast path: <=3 directionals + ambient in one matrix pair. Clamp+write. */
            /* Pass 3: combine to RGB. XMTRX = COLOR; FTRV((i0,i1,i2,1)) = (R,G,B,_). */
            shz_xmtrx_load_4x4((const float*)sColorMtx);
            for (int i = 0; i < n; i++) {
                LoadedVertex* d = &sVertexBuffer[v0 + i];
                shz_vec4_t rgb = shz_xmtrx_transform_vec4(sLightInten[i]);
                float r = rgb.x > 1.0f ? 1.0f : rgb.x;
                float g = rgb.y > 1.0f ? 1.0f : rgb.y;
                float b = rgb.z > 1.0f ? 1.0f : rgb.z;
                d->color.r = (uint8_t)(r * 255.0f);
                d->color.g = (uint8_t)(g * 255.0f);
                d->color.b = (uint8_t)(b * 255.0f);
            }
        } else {
            /* >3 directionals: add a second batch (lights 3..6, no ambient) and
               clamp only after summing both batches. */
            /* Pass 2b: batch-2 intensities. XMTRX = COEFF2 (4x4); FTRV(normal,w=0)
               lanes x,y,z,w = cos of lights 3,4,5,6. */
            shz_xmtrx_load_4x4((const float*)sCoeffMtx2);
            for (int i = 0; i < n; i++) {
                Vtx_t* v = &src[i].v;
                shz_vec4_t it = shz_xmtrx_transform_vec4(shz_vec3_vec4(
                    shz_vec3_init((float)(s8)v->cn[0], (float)(s8)v->cn[1], (float)(s8)v->cn[2]), 0.0f));
                sLightInten2[i].x = (it.x > 0.0f) ? it.x : 0.0f;
                sLightInten2[i].y = (it.y > 0.0f) ? it.y : 0.0f;
                sLightInten2[i].z = (it.z > 0.0f) ? it.z : 0.0f;
                sLightInten2[i].w = (it.w > 0.0f) ? it.w : 0.0f;
            }

            /* Pass 3a: batch-1 color -> unclamped float accumulator. */
            shz_xmtrx_load_4x4((const float*)sColorMtx);
            for (int i = 0; i < n; i++) {
                shz_vec4_t rgb = shz_xmtrx_transform_vec4(sLightInten[i]);
                sLightAccum[i][0] = rgb.x;
                sLightAccum[i][1] = rgb.y;
                sLightAccum[i][2] = rgb.z;
            }

            /* Pass 3b: batch-2 color, sum onto accumulator, THEN clamp+write. */
            shz_xmtrx_load_4x4((const float*)sColorMtx2);
            for (int i = 0; i < n; i++) {
                LoadedVertex* d = &sVertexBuffer[v0 + i];
                shz_vec4_t rgb = shz_xmtrx_transform_vec4(sLightInten2[i]);
                float r = sLightAccum[i][0] + rgb.x;
                float g = sLightAccum[i][1] + rgb.y;
                float b = sLightAccum[i][2] + rgb.z;
                r = r > 1.0f ? 1.0f : r;
                g = g > 1.0f ? 1.0f : g;
                b = b > 1.0f ? 1.0f : b;
                d->color.r = (uint8_t)(r * 255.0f);
                d->color.g = (uint8_t)(g * 255.0f);
                d->color.b = (uint8_t)(b * 255.0f);
            }
        }

        /* Point lights (F3DZEX2 positional lighting, as GLideN64's Zelda MM path computes
           it): redo the colour of these vertices with the point lights attenuated by
           distance. Treated as directionals (their position bytes read as a direction, at
           full strength), they lit the fall into Termina bright tan and purple, where the
           N64 keeps the tunnel dark. */
        if ((sGeometryMode & G_LIGHTING_POSITIONAL) && sNumLights > 0) {
            int nl = sNumLights < 7 ? sNumLights : 7, anyPoint = 0;

            for (int l = 0; l < nl; l++) anyPoint |= sLights[l].point;
            if (anyPoint) {
                const float(*m)[4] = (const float(*)[4])rsp.modelview_stack[rsp.modelview_stack_size - 1];

                for (int i = 0; i < n; i++) {
                    Vtx_t* v = &src[i].v;
                    LoadedVertex* d = &sVertexBuffer[v0 + i];
                    float px = v->ob[0], py = v->ob[1], pz = v->ob[2];
                    /* vertex by the modelview (world space in MM: the view is in the projection) */
                    float wx = px * m[0][0] + py * m[1][0] + pz * m[2][0] + m[3][0];
                    float wy = px * m[0][1] + py * m[1][1] + pz * m[2][1] + m[3][1];
                    float wz = px * m[0][2] + py * m[1][2] + pz * m[2][2] + m[3][2];
                    float nx = (s8)v->cn[0] * (1.0f / 127.0f), ny = (s8)v->cn[1] * (1.0f / 127.0f);
                    float nz = (s8)v->cn[2] * (1.0f / 127.0f);
                    float r = sAmbient.r, g = sAmbient.g, b = sAmbient.b;

                    for (int l = 0; l < nl; l++) {
                        const PCLight* L = &sLights[l];
                        float inten;

                        if (L->point) {
                            float lx = L->pos[0] - wx, ly = L->pos[1] - wy, lz = L->pos[2] - wz;
                            /* the microcode doubles the z term of the distance */
                            float k = lx * lx + ly * ly + lz * lz * 2.0f;
                            float ks = sqrtf(k), ksf = floorf(ks), dd, ox, oy, oz;

                            if (ks < 1e-6f) continue;
                            /* into object space (modelview 3x3 transposed, as the RSP does) */
                            ox = lx * m[0][0] + ly * m[0][1] + lz * m[0][2];
                            oy = lx * m[1][0] + ly * m[1][1] + lz * m[1][2];
                            oz = lx * m[2][0] + ly * m[2][1] + lz * m[2][2];
                            ox = 4.0f * ox / ks; oy = 4.0f * oy / ks; oz = 4.0f * oz / ks;
                            ox = ox > 1.0f ? 1.0f : (ox < -1.0f ? -1.0f : ox);
                            oy = oy > 1.0f ? 1.0f : (oy < -1.0f ? -1.0f : oy);
                            oz = oz > 1.0f ? 1.0f : (oz < -1.0f ? -1.0f : oz);
                            inten = ox * nx + oy * ny + oz * nz;
                            inten = inten > 1.0f ? 1.0f : inten;
                                                        /* GLideN64's FIXED2FLOATRECIP16 is 1/65536 (s15.16), not 1/16.
                               With 1/16 a torch (kl 255) lit nothing past a unit or two:
                               Beneath the Well and the Astral Observatory rendered at half
                               the N64's brightness. */
                            dd = (ksf * L->kl * 2.0f + ksf * ksf * L->kq * (1.0f / 8.0f)) * (1.0f / 65536.0f) + 1.0f;
                            inten /= dd;
                        } else {
                            /* directional: per-light cosine from pass 2 */
                            inten = (l < 3) ? (l == 0 ? sLightInten[i].x : l == 1 ? sLightInten[i].y : sLightInten[i].z)
                                            : (l == 3 ? sLightInten2[i].x : l == 4 ? sLightInten2[i].y
                                               : l == 5 ? sLightInten2[i].z : sLightInten2[i].w);
                        }
                        if (inten > 0.0f) {
                            r += L->r * inten;
                            g += L->g * inten;
                            b += L->b * inten;
                        }
                    }
                    d->color.r = (uint8_t)((r > 1.0f ? 1.0f : r) * 255.0f);
                    d->color.g = (uint8_t)((g > 1.0f ? 1.0f : g) * 255.0f);
                    d->color.b = (uint8_t)((b > 1.0f ? 1.0f : b) * 255.0f);
                }
            }
        }

        /* Texgen pass: env-map UVs. XMTRX = ENV; FTRV(raw normal) = (dotX,dotY,_). */
        if (texgen) {
            /* Amplify env-map UV variation for the Morpha tentacle to tighten its
               smeared caustics. Gated on the tentacle's tile-0 texture (same as the
               recolor gate) so it can't catch other env-mapped surfaces like Link's
               spin-charge effect. texAddr is set at texture-load (before this vertex
               command), so it's valid here even though the texture isn't resolved yet;
               pc_resolve_addr on both sides makes the segment/load state irrelevant. */
            float tg_mul = (DC_MORPHA && pc_resolve_addr(sTiles[0].texAddr) == pc_resolve_addr(gMorphaWaterTex))
                               ? MORPHA_TEXGEN_MUL : 1.0f;
            shz_xmtrx_load_3x3((const shz_mat3x3_t*)sEnvMtx);
            for (int i = 0; i < n; i++) {
                Vtx_t* v = &src[i].v;
                LoadedVertex* d = &sVertexBuffer[v0 + i];
                shz_vec3_t dt = shz_xmtrx_transform_vec3(
                    shz_vec3_init((float)(s8)v->cn[0], (float)(s8)v->cn[1], (float)(s8)v->cn[2]));
                float dotX = dt.x, dotY = dt.y;
                if (sGeometryMode & G_TEXTURE_GEN_LINEAR) {
                    /* Linear-in-angle mapping, monotonic over the whole normal
                       range and oriented like the plain path (dot = -1 -> 0,
                       dot = 0 -> 0.5, dot = +1 -> 1).
                       The previous |dot| cubic folded the mapping at dot = 0, so
                       every surface whose normal swept past perpendicular-to-
                       lookat showed a crease that travelled across it as the
                       model turned (Triforce side faces, HW 2026-09-09).
                       Range is deliberately [0,1] x the full gsSPTexture scale,
                       NOT the [0,0.5] the MK64/SM64 ports use: the old cubic
                       spanned [0,0.5] but traversed it TWICE per sweep, so [0,1]
                       once is what keeps this renderer's long-standing amount of
                       pattern movement per unit of rotation. Halving it to match
                       those ports washed out every env map in the game (rupees,
                       HW 2026-09-09) for no gain. */
                    if (dotX >  1.0f) dotX =  1.0f; else if (dotX < -1.0f) dotX = -1.0f;
                    if (dotY >  1.0f) dotY =  1.0f; else if (dotY < -1.0f) dotY = -1.0f;
                    dotX = acosf(-dotX) * (1.0f / 3.14159265f);
                    dotY = acosf(-dotY) * (1.0f / 3.14159265f);
                } else {
                    dotX = dotX * 0.5f + 0.5f;
                    dotY = dotY * 0.5f + 0.5f;
                }
                d->u = dotX * rsp.texture_scale_s * tg_mul * tpScale;
                d->v = dotY * rsp.texture_scale_t * tg_mul * tpScale;
            }
        }
    }
#ifdef DC_BOOT_TRACE
    /* lit vertex batches that come out near black: dump their state (once per 60 frames, max 10) */
    if (lightingEnabled && (sFrameCount % 60) == 0) {
        static int sDarkFrame = -1, sDarkLogged = 0;
        LoadedVertex* d0 = &sVertexBuffer[v0];

        if (sDarkFrame != sFrameCount) {
            sDarkFrame = sFrameCount;
            sDarkLogged = 0;
        }
        if (d0->color.r + d0->color.g + d0->color.b < 24 && sDarkLogged++ < 10) {
            Vtx_tn* sn = &src[0].n;

            printf("DARKTRACE f%d n %d vcol %02X%02X%02X normal %d %d %d nl %d amb %.2f %.2f %.2f l0 %.2f %.2f %.2f "
                   "prim %.2f %.2f %.2f env %.2f %.2f %.2f comb %d %d %d %d / %d %d %d %d tex %08X vtx %08X geo %08X\n",
                   sFrameCount, n, d0->color.r, d0->color.g, d0->color.b, sn->n[0], sn->n[1], sn->n[2], sNumLights,
                   sAmbient.r, sAmbient.g, sAmbient.b, sLights[0].r, sLights[0].g, sLights[0].b, sPrimColor[0],
                   sPrimColor[1], sPrimColor[2], sEnvColor[0], sEnvColor[1], sEnvColor[2], sCombinerState.a0,
                   sCombinerState.b0, sCombinerState.c0, sCombinerState.d0, sCombinerState.a1, sCombinerState.b1,
                   sCombinerState.c1, sCombinerState.d1, (unsigned)sCurTexAddr, (unsigned)w1, (unsigned)sGeometryMode);
        }
    }
#endif
    PROF_END(sPF_Vtx);
}
#define recip255 0.00392157f
static void handle_light(u32 w0, u32 w1) {
    // F3DEX2 MOVEMEM encoding: bits[15:8] = ofs/8, bits[7:0] = idx
    // Light offsets: G_MVO_L0=48, G_MVO_L1=72, ... each 24 bytes apart
    // gSPLight(pkt, l, n) uses offset = n*24+24
    // gSPLookAt uses offsets 0 (X) and 24 (Y)
    int ofs = ((w0 >> 8) & 0xFF) * 8;
    int lightIdx = (ofs - 48) / 24;  // 0-based: L0→0, L1→1, ...

    void* data = pc_resolve_addr(w1);
    if (!data)
        return;

    u8* bytes = (u8*)data;
#ifdef DC_REGION_TRACE
    if (sDbgFrameNo == 200)
        printf("LIGHTCMD ofs %d idx %d nl %d rgb %02X%02X%02X dir %d,%d,%d at %08X\n", ofs, lightIdx, sNumLights,
               bytes[0], bytes[1], bytes[2], (s8)bytes[8], (s8)bytes[9], (s8)bytes[10], (unsigned)w1);
#endif

    // LookAt vectors: offset 0 = LookAtX, offset 24 = LookAtY
    if (ofs == 0) {
        // LookAt X — direction at bytes 8,9,10 (same layout as Light_t)
        sLookAtX[0] = (float)(s8)bytes[8];
        sLookAtX[1] = (float)(s8)bytes[9];
        sLookAtX[2] = (float)(s8)bytes[10];
        shz_vec3_t sLookAtXIdxVec = shz_vec3_normalize(shz_vec3_deref(sLookAtX));
        sLookAtX[0] = sLookAtXIdxVec.x;
        sLookAtX[1] = sLookAtXIdxVec.y;
        sLookAtX[2] = sLookAtXIdxVec.z;

        sLookAtValid = 1;
        
        return;
    }
    if (ofs == 24) {
        // LookAt Y
        sLookAtY[0] = (float)(s8)bytes[8];
        sLookAtY[1] = (float)(s8)bytes[9];
        sLookAtY[2] = (float)(s8)bytes[10];
        shz_vec3_t sLookAtYIdxVec = shz_vec3_normalize(shz_vec3_deref(sLookAtY));
        sLookAtY[0] = sLookAtYIdxVec.x;
        sLookAtY[1] = sLookAtYIdxVec.y;
        sLookAtY[2] = sLookAtYIdxVec.z;
        return;
    }

    if (lightIdx >= 0 && lightIdx < sNumLights && lightIdx < MAX_LIGHTS) {
        /* Point light (PointLight_t: kc at byte 3 nonzero; pos s16[3] at 8; kl at 7, kq at 14).
           MM builds these at run time (Lights_BindPoint), so they are native structs. */
        sLights[lightIdx].point = bytes[3] != 0;
        if (sLights[lightIdx].point) {
            s16 pos[3];

            memcpy(pos, bytes + 8, sizeof(pos));
            sLights[lightIdx].pos[0] = pos[0];
            sLights[lightIdx].pos[1] = pos[1];
            sLights[lightIdx].pos[2] = pos[2];
            sLights[lightIdx].kl = bytes[7];
            sLights[lightIdx].kq = bytes[14];
        }
        // Directional light
        sLights[lightIdx].r = bytes[0] * recip255;
        sLights[lightIdx].g = bytes[1] * recip255;
        sLights[lightIdx].b = bytes[2] * recip255;

        // Direction (signed bytes at offset 8, 9, 10 in Light_t)
        sLights[lightIdx].dir[0] = (float)(s8)bytes[8];
        sLights[lightIdx].dir[1] = (float)(s8)bytes[9];
        sLights[lightIdx].dir[2] = (float)(s8)bytes[10];
        shz_vec3_t sLightIdxVec = shz_vec3_normalize(shz_vec3_deref(sLights[lightIdx].dir));
        sLights[lightIdx].dir[0] = sLightIdxVec.x;
        sLights[lightIdx].dir[1] = sLightIdxVec.y;
        sLights[lightIdx].dir[2] = sLightIdxVec.z;
    } else if (lightIdx == sNumLights) {
        // Ambient light (placed right after the last directional light)
        sAmbient.r = bytes[0] * recip255;
        sAmbient.g = bytes[1] * recip255;
        sAmbient.b = bytes[2] * recip255;
    }
    sLightMtxDirty = 1;
}

static void handle_setgeometrymode(u32 w1) {
    sGeometryMode |= w1;
}

static void handle_cleargeometrymode(u32 w1) {
    sGeometryMode &= ~w1;
}

static void handle_setnum_lights(u32 w1) {
    // Number of directional lights
    sNumLights = (w1 / 24);
    if (sNumLights > MAX_LIGHTS)
        sNumLights = MAX_LIGHTS;
}

/* Fast emit for non-clipped triangles — reads pre-transformed data from LoadedVertex.
   No perspective divide, no viewport transform, no ClipVertex construction. */
/* --- Emit-invariant cache --- texture/tile/combiner/prim/env state is constant
   across many triangles, so derive the per-vertex constants ONCE per state change
   instead of per triangle (was: 2 divides + shift calc + a full get_combiner_color
   on EVERY triangle). sEmitCacheDirty is set by every handler that writes a dep. */
static DC_HOT float sEC_invTexW = 1.0f, sEC_invTexH = 1.0f;
static DC_HOT float sEC_uls = 0.0f, sEC_ult = 0.0f;
static DC_HOT float sEC_uShiftMul = 1.0f, sEC_vShiftMul = 1.0f;
static DC_HOT int sEC_shadeConst = 0;
static DC_HOT int sEC_combAffine = 0;         /* combiner is affine in shade: out = A*shade + B */
static DC_HOT float sEC_combA[4] = { 1, 1, 1, 1 };
static DC_HOT float sEC_combB[4] = { 0, 0, 0, 0 };
static DC_HOT u32 sEC_precompArgb = 0;
/* fog_oargb (the dual-purpose offset-color / vertex-fog-coeff field) is a
   per-state CONSTANT whenever sDoAdd != 0 (it packs env/prim color and never
   reads src->fog) — precompute once per state change instead of per vertex. */
static DC_HOT int sEC_fogConst = 0;
static DC_HOT u32 sEC_fogOargbConst = 0;
/* emit_cache_rebuild's combiner part: the colour for constant-shade modes, or the affine
   A*shade + B form, and the constant offset colour (see the comments inside) */
static void comb_memo_compute(void) {
        sEC_shadeConst = !sCombinerState.uses_shade;
        if (sEC_shadeConst) {
            float dummy[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            float combined[4];
            get_combiner_color(dummy, combined);
            u32 w0_comb = (u32)(sCombineMode >> 32);
            if (((w0_comb >> 0) & 0x1F) == 5) {
                combined[0] *= sEnvColor[0];
                combined[1] *= sEnvColor[1];
                combined[2] *= sEnvColor[2];
            }
            u8 cr = (uint8_t)(combined[0] * 255.0f);
            u8 cg = (uint8_t)(combined[1] * 255.0f);
            u8 cb = (uint8_t)(combined[2] * 255.0f);
            u8 ca = (uint8_t)(combined[3] * 255.0f);
            sEC_precompArgb = (ca << 24) | (cr << 16) | (cg << 8) | cb;
        }

        /* Precompute the combiner as affine in shade: out[c] = A[c]*shade[c] + B[c].
           get_combiner_color is per-channel affine for the vast majority of OoT
           combiners (texel*shade, prim/env lerps, etc.), so derive A,B from shade=0
           and shade=1, then verify at shade=0.5 (catches clamps / non-affine). Per
           vertex this becomes 4 madds instead of the full mux dispatch. */
        sEC_combAffine = 0;
        if (!sEC_shadeConst) {
            float s0[4] = { 0, 0, 0, 0 }, s1[4] = { 1, 1, 1, 1 }, sh[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
            float o0[4], o1[4], oh[4];
            get_combiner_color(s0, o0);
            get_combiner_color(s1, o1);
            get_combiner_color(sh, oh);
            const float E = 0.01f;
            int affine = 1;
            for (int c = 0; c < 4; c++) {
                float A = o1[c] - o0[c], B = o0[c];
                if (fabsf(A * 0.5f + B - oh[c]) > E) { affine = 0; break; }
                sEC_combA[c] = A; sEC_combB[c] = B;
            }
            if (affine) {
                sEC_combAffine = 1;
                /* env-mult post-step (combine mode == 5) scales RGB by env: fold in. */
                u32 w0_comb = (u32)(sCombineMode >> 32);
                if (((w0_comb >> 0) & 0x1F) == 5) {
                    for (int c = 0; c < 3; c++) { sEC_combA[c] *= sEnvColor[c]; sEC_combB[c] *= sEnvColor[c]; }
                }
            }
        }
        /* fog_oargb hoist: in the sDoAdd!=0 modes the offset-color field is a pure
           per-state constant (env/prim color packed, no src->fog) — pack it once.
           sDoAdd is current here (get_combiner_color above derives it; its deps —
           combiner/env/prim — all invalidate this cache). sDoAdd==0 stays per-vertex
           (src->fog<<24). 3/6/10 are currently dead paths but kept for parity. */
        if (sDoAdd == 1 || sDoAdd == 2) {
            sEC_fogOargbConst = 0xff000000u | ((u32)(u8)(sEnvColor[0]*255.0f) << 16) |
                                ((u32)(u8)(sEnvColor[1]*255.0f) << 8) | (u32)(u8)(sEnvColor[2]*255.0f);
            sEC_fogConst = 1;
        } else if (sDoAdd == 3 || sDoAdd == 6) {
            sEC_fogOargbConst = 0xff000000u | ((u32)(u8)(sPrimColor[0]*255.0f) << 16) |
                                ((u32)(u8)(sPrimColor[1]*255.0f) << 8) | (u32)(u8)(sPrimColor[2]*255.0f);
            sEC_fogConst = 1;
        } else if (sDoAdd == 10) {
            sEC_fogOargbConst = 0xFFFF0000u;
            sEC_fogConst = 1;
        } else {
            sEC_fogConst = 0;
        }
}

typedef struct {
    u64 mode, prim;
    u32 env, flags, precompArgb, fogOargbConst;
    float A[4], B[4];
    u8 valid, envValid, shadeConst, affine, fogConst;
} CombMemo;
#define COMB_MEMO_N 32
static CombMemo sCombMemo[COMB_MEMO_N];

static void emit_cache_rebuild(void) {
    sEC_invTexW = shz_divf_fsrra(sCurrentTexUScale, (float)(sCurrentTexWidth > 0 ? sCurrentTexWidth : 1));
    sEC_invTexH = shz_divf_fsrra(sCurrentTexVScale, (float)(sCurrentTexHeight > 0 ? sCurrentTexHeight : 1));
    sEC_uls = sCurrentUls;
    sEC_ult = sCurrentUlt;
    int shifts = sTiles[0].shifts, shiftt = sTiles[0].shiftt;
    sEC_uShiftMul = 1.0f; sEC_vShiftMul = 1.0f;
    if (shifts > 0 && shifts < 11) sEC_uShiftMul = shz_invf_fsrra((float)(1 << shifts));
    else if (shifts >= 11) sEC_uShiftMul = (float)(1 << (16 - shifts));
    if (shiftt > 0 && shiftt < 11) sEC_vShiftMul = shz_invf_fsrra((float)(1 << shiftt));
    else if (shiftt >= 11) sEC_vShiftMul = (float)(1 << (16 - shiftt));
    /* The combiner results below depend only on the combine mode and prim/env colour
       (sTexSubst is 1/1 outside one temporary block), not on texture state, which
       dirties this cache far more often (every settile/loadtile/texture bind). */
    if (sCombCacheDirty) {
        sCombCacheDirty = 0;
#if !defined(DC_NO_COMB_MEMO) && !defined(DC_NO_REDUN_SKIP)
        /* The results below are a pure function of the combine mode, the prim/env colours
           and LOD fraction (their command words), the texel stand-in and the derived add /
           recolour flags: a small cache keyed by those skips the three combiner evaluations
           for modes and colours seen before (draws alternate between a few). Not for the
           per-frame reset combiner (rsp_reset), which sCombineMode does not describe. */
        if (!sCombineValid) {
            comb_memo_compute();
        } else {
            cc_update_state(); /* what the first get_combiner_color in comb_memo_compute does */
            const u32 flags = (u32)sDoAdd | ((u32)sShadeAdd << 4) | ((u32)sRecolorActive << 5) |
                              ((u32)sRecolorMode << 6) | ((sTexSubst1 != 0.0f) ? 0x100u : 0u);
            u32 h = (u32)sCombineMode * 0x9E3779B1u ^ (u32)(sCombineMode >> 32) * 0x85EBCA6Bu ^
                    (u32)sPrimKey * 0xC2B2AE35u ^ (u32)(sPrimKey >> 32) * 0x27D4EB2Fu ^ (u32)sEnvKey * 0x165667B1u ^
                    flags * 0xD3A2646Cu;
            CombMemo* const m = &sCombMemo[(h ^ (h >> 15)) & (COMB_MEMO_N - 1)];
            if (m->valid && m->mode == sCombineMode && m->prim == sPrimKey && m->env == (u32)sEnvKey &&
                m->envValid == (sEnvKey != ~0ull) && m->flags == flags) {
#ifdef DC_COMB_MEMO_CHECK
                comb_memo_compute();
                if (sEC_shadeConst != m->shadeConst || sEC_combAffine != m->affine ||
                    (m->shadeConst && sEC_precompArgb != m->precompArgb) || sEC_fogConst != m->fogConst ||
                    (m->fogConst && sEC_fogOargbConst != m->fogOargbConst) ||
                    (m->affine && (memcmp(sEC_combA, m->A, sizeof(m->A)) | memcmp(sEC_combB, m->B, sizeof(m->B))))) {
                    static u32 sBad;
                    if (sBad++ < 20)
                        printf("COMBMEMO mismatch mode %08X%08X\n", (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode);
                }
                {
                    static u32 sHits;
                    if ((++sHits & 0xFFFF) == 0) printf("COMBMEMO %u hits checked\n", (unsigned)sHits);
                }
#endif
                sEC_shadeConst = m->shadeConst;
                sEC_precompArgb = m->precompArgb;
                sEC_combAffine = m->affine;
                memcpy(sEC_combA, m->A, sizeof(m->A));
                memcpy(sEC_combB, m->B, sizeof(m->B));
                sEC_fogOargbConst = m->fogOargbConst;
                sEC_fogConst = m->fogConst;
            } else {
                comb_memo_compute();
                m->valid = 1;
                m->mode = sCombineMode;
                m->prim = sPrimKey;
                m->env = (u32)sEnvKey;
                m->envValid = (sEnvKey != ~0ull);
                m->flags = flags;
                m->shadeConst = (u8)sEC_shadeConst;
                m->precompArgb = sEC_precompArgb;
                m->affine = (u8)sEC_combAffine;
                memcpy(m->A, sEC_combA, sizeof(m->A));
                memcpy(m->B, sEC_combB, sizeof(m->B));
                m->fogOargbConst = sEC_fogOargbConst;
                m->fogConst = (u8)sEC_fogConst;
            }
        }
#else
        comb_memo_compute();
#endif
    }

    sEmitCacheDirty = 0;

    sEmitVer++;
    sTriSetupOk = sInvisOk = 0;
}

typedef struct TriSetup {
    int damage, morpha, untexFog, ufr, ufg, ufb, envMul;
    u32 dim, triKey;
    int adv2D, advSky, zmode; /* zmode: 0 1/w * zscale, 1 overlay (s2DDepth), 2 sky (sSkyZ) */
    float zscale, zbias;
    int mtexState, mtSky, mtSilInTex1;
    u8 mtBaseInv;
    u8 fastOk; /* no two-texture pass, constant depth or decal offset: emit_triangle_fast's direct path */
} TriSetup;
static DC_HOT TriSetup sTS;
static void tri_setup_build(void) {
    /* Everything below that is constant over the triangle is read once here: the loop
       calls functions (get_combiner_color, resolve_tile_texture) that the compiler must
       assume can change any global, so per-vertex reads were re-loaded 3 times each. */
    const int damage = sDamageFlash;
    const int affine = sEC_combAffine;
    const int shade_const = sEC_shadeConst;
    sTS.envMul = (((u32)(sCombineMode >> 32)) & 0x1F) == 5;
    /* Morpha tentacle recolor: dark-blue translucent body + bright white
       highlights. PVR does rgb = TEXEL0(caustic)*packed_rgb + oargb, so set
       oargb = body color D and packed_rgb = (white - D): caustic 0 -> D,
       caustic 1 -> white. Alpha tracks caustic via the I8 texel (MODULATEALPHA),
       so the body is naturally translucent; MORPHA_BODY_ALPHA scales it overall.
       Gated on the tentacle's tile-0 texture (gMorphaWaterTex) so it can't catch
       other sDoAdd==2 blue-env surfaces (e.g. Link's spin-charge effect). The
       water body shares this texture but is sDoAdd==0, so it stays excluded. */
    const int morpha = sTS.morpha = (DC_MORPHA && sDoAdd == 2 && sTiles[0].texture &&
                        pc_resolve_addr(sTiles[0].texture->addr) == pc_resolve_addr(gMorphaWaterTex));
    /* Untextured + fog (e.g. the black backdrop shell of the Lost Woods intro, which the
       N64 fogs to grey): blend toward the fog colour here, as the RDP blender would. */
    const int untexFog = sTS.untexFog = (sGeometryMode & G_FOG) && !sDoAdd && !damage &&
                         (sCurrentboundTexture == NULL || sCurrentboundTexture->id == 0);
    int ufr = 0, ufg = 0, ufb = 0;
    if (untexFog) {
        ufr = (int)(u32)(sFogColor[0] * 255.0f);
        ufg = (int)(u32)(sFogColor[1] * 255.0f);
        ufb = (int)(u32)(sFogColor[2] * 255.0f);
    }
    sTS.ufr = ufr;
    sTS.ufg = ufg;
    sTS.ufb = ufb;
    sTS.damage = damage;
    /* Pause backdrop: darken the frozen world (only inside the PBG bracket)
       so the depth-squashed, roughly-sorted scene reads as a dim backdrop
       behind the menu. Scales the modulate color; sPauseBackdropDim is the
       brightness (255 = full) ramped down fast by z_play. Note: pure-REPLACE
       surfaces (e.g. some skybox) ignore vertex color and won't dim here. */
    const u32 dim = sTS.dim = (sPauseBackdropZ && sPauseBackdropDim < 255) ? sPauseBackdropDim : 255u;
    /* Depth: a constant for overlays / no-z TR (forced to the front so autosort doesn't
       bury transition overlays) and OPA-phase no-z sky (see SKY_Z_START); else 1/w,
       biased into near bands for the pause menu (UI over pages over world). */
    sTS.adv2D = sIsOrtho || (!sDepthTestEnabled && sPvrCurrentList == PVR_LIST_TR_POLY);
    sTS.advSky = !sDepthTestEnabled && (sTrBuffering || sPtBuffering) && sPvrCurrentList == PVR_LIST_OP_POLY;
    float zscale = 1.0f;
    sTS.zmode = 0;
    if (sTS.adv2D) {
        sTS.zmode = 1; /* s2DDepth * 1e6, read per triangle */
    } else if (sTS.advSky && !sPauseMenuNear && !sPauseUINear) {
        sTS.zmode = 2; /* sSkyZ, read per triangle */
    } else if (sPauseUINear) {
        zscale = PAUSE_UI_ZSCALE * (1.0f + sMenuLayer * MENU_LAYER_EPS);
    } else if (sPauseMenuNear) {
        zscale = PAUSE_MENU_ZSCALE * (1.0f + sMenuLayer * MENU_LAYER_EPS);
    }
    sTS.zscale = zscale;
    sTS.zbias = sPolygonOffsetBias;
    /* Two-texture blend: pass 2 vertices for tile 1 (see flush_multitex_pass2). */
    const int mtexState = sTS.mtexState = sMultiTexEnabled && !sProdActive &&
                          (sDrawingSkybox || sDepthWriteEnabled || sProdMulPass ||
                           (sCombinerState.alpha_uses_texture && sBlendingEnabled)) &&
                          (sTiles[1].texDirty ? (resolve_tile_texture(1), 1) : 1) && sTiles[1].texture != NULL;
    u8 mtBaseInv = 0;
    int mtSky = 0, mtSilInTex1 = 0;
    if (mtexState) {
        /* Use prim_lod_frac as blend alpha when combiner uses it, otherwise env_alpha */
        float blend_f = (sPrimLodFrac > 0.001f) ? sPrimLodFrac : sEnvColor[3];
        mtSky = sDrawingSkybox;
        if (mtSky) blend_f = sPrimColor[3];
        mtBaseInv = 255 - (u8)(blend_f * 255.0f);
        mtSilInTex1 = mtx_mask_is_tex1() && mtx_needs_stencil();
    }
    sTS.mtBaseInv = mtBaseInv;
    sTS.mtSky = mtSky;
    sTS.mtSilInTex1 = mtSilInTex1;

    {
        u32 h = sEmitVer * 0x9E3779B1u;

        h ^= (u32)damage | ((u32)morpha << 1) | ((u32)untexFog << 2) | ((u32)shade_const << 3) | ((u32)affine << 4);
        h = (h ^ (dim | (sVisMonoCur ? 0x100u : 0u))) * 0x85EBCA6Bu;
        h ^= sVisMonoCur;
        if (damage) h = (h ^ ((u32)sDamageR | ((u32)sDamageG << 8) | ((u32)sDamageB << 16))) * 0xC2B2AE35u;
        if (untexFog) h = (h ^ ((u32)ufr | ((u32)ufg << 8) | ((u32)ufb << 16))) * 0xC2B2AE35u;
        sTS.triKey = h | 1u;
    }
    sTS.fastOk = (u8)(!sTS.mtexState && sTS.zmode == 0 && !(sTS.zbias > 0.0f));
    sTriSetupOk = 1;
}

/* A vertex's emitted colour, offset colour and texture coordinates under the current state
   (sTS, the emit cache), into vc with the state key. Out of line: emit_triangle_fast's per-vertex
   loop runs it once per vertex per state, and reuses vc for the vertex's other triangles. */
static __attribute__((noinline)) void evc_fill(const LoadedVertex* src, EmitVtxCache* vc, u32 triKey) {
#ifdef DC_EMIT_STATS
    gDcEsEvc++;
#endif
#ifdef DC_TEST_NOEVC /* test only: no per-vertex colour/UV work (wrong picture), to time it */
    vc->key = triKey;
    vc->argb = 0xFF808080u;
    vc->oargb = 0;
    vc->u = vc->v = 0.0f;
    return;
#endif
    const int damage = sTS.damage;
    const int fogConstOn = sEC_fogConst;
    const u32 fogConstVal = sEC_fogOargbConst;
    const int shade_const = sEC_shadeConst;
    const u32 precomputed_argb = sEC_precompArgb;
    const int affine = sEC_combAffine;
    const int envMul = sTS.envMul;
    const int morpha = sTS.morpha;
    const int untexFog = sTS.untexFog;
    const int ufr = sTS.ufr, ufg = sTS.ufg, ufb = sTS.ufb;
    const u32 dim = sTS.dim;
    uint32_t fog_oargb;
    u32 packed_color;

    /* Damage-flash redirect: scale the captured per-object color by this
       vertex's fog coefficient and pack it into the post-texture offset color
       (PVR adds oargb after texturing: tex*shade + oargb). Header fog is forced
       off while the flag is set, so this is the only fog contribution and it's
       a per-object color instead of the global gray register. */
    if (damage) {
        float f = src->fog * (1.0f / 255.0f);
        fog_oargb = 0xff000000u
                  | ((u32)(u8)(sDamageR * f) << 16)
                  | ((u32)(u8)(sDamageG * f) << 8)
                  |  (u32)(u8)(sDamageB * f);
    } else {
        fog_oargb = fogConstOn ? fogConstVal : ((u32)src->fog << 24);
        if (sShadeAdd)
            fog_oargb |= ((u32)src->color.r << 16) | ((u32)src->color.g << 8) | (u32)src->color.b;
    }

    if (shade_const) {
        packed_color = precomputed_argb;
    } else if (affine) {
        /* out = A*shade + B (precomputed per state) -- 4 madds, not the mux eval. */
        float sr = src->color.r * (1.0f / 255.0f), sg = src->color.g * (1.0f / 255.0f);
        float sb = src->color.b * (1.0f / 255.0f), sa = src->color.a * (1.0f / 255.0f);
        float r = sEC_combA[0] * sr + sEC_combB[0];
        float g = sEC_combA[1] * sg + sEC_combB[1];
        float b = sEC_combA[2] * sb + sEC_combB[2];
        float a = sEC_combA[3] * sa + sEC_combB[3];
        r = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
        g = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
        b = b < 0.0f ? 0.0f : (b > 1.0f ? 1.0f : b);
        a = a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
        packed_color = ((u32)(u8)(a * 255.0f) << 24) | ((u32)(u8)(r * 255.0f) << 16) |
                       ((u32)(u8)(g * 255.0f) << 8) | (u32)(u8)(b * 255.0f);
    } else {
        float shade[4] = {
            src->color.r * (1.0f / 255.0f), src->color.g * (1.0f / 255.0f),
            src->color.b * (1.0f / 255.0f), src->color.a * (1.0f / 255.0f)
        };
        float combined[4];
        get_combiner_color(shade, combined);
        if (envMul) {
            combined[0] *= sEnvColor[0];
            combined[1] *= sEnvColor[1];
            combined[2] *= sEnvColor[2];
        }
        u8 cr = (uint8_t)(combined[0] * 255.0f);
        u8 cg = (uint8_t)(combined[1] * 255.0f);
        u8 cb = (uint8_t)(combined[2] * 255.0f);
        u8 ca = (uint8_t)(combined[3] * 255.0f);
        packed_color = (ca << 24) | (cr << 16) | (cg << 8) | cb;
    }
    if (damage) {
        /* fog is a lerp toward the fog colour, not an add: scale the lit colour by 1-f
           (with the add alone, white parts of Link stayed white through the red flash) */
        const u32 k = 255u - src->fog;
        const u32 r = ((packed_color >> 16) & 0xFF) * k / 255u, g = ((packed_color >> 8) & 0xFF) * k / 255u;
        const u32 b = (packed_color & 0xFF) * k / 255u;

        packed_color = (packed_color & 0xFF000000u) | (r << 16) | (g << 8) | b;
    }
    if (morpha) {
        u8 a = (u8)(((packed_color >> 24) & 0xFF) * MORPHA_BODY_ALPHA);
        packed_color = ((u32)a << 24) | 0xffffff;
        fog_oargb = 0xff000000u | ((u32)MORPHA_BODY_R << 16) |
                    ((u32)MORPHA_BODY_G << 8) | (u32)MORPHA_BODY_B;
    }
    if (untexFog) {
        int f = src->fog;
        int r = (packed_color >> 16) & 0xFF, g = (packed_color >> 8) & 0xFF, b = packed_color & 0xFF;
        r += (ufr - r) * f / 255;
        g += (ufg - g) * f / 255;
        b += (ufb - b) * f / 255;
        packed_color = (packed_color & 0xFF000000u) | ((u32)r << 16) | ((u32)g << 8) | (u32)b;
    }
    if (sVisMonoCur) { /* flashback desaturation; off almost always, so test it once */
        packed_color = vismono_argb(packed_color);
        fog_oargb = vismono_argb(fog_oargb);
    }
    if (dim < 255u) {
        u32 a = packed_color & 0xFF000000u;
        u32 r = (((packed_color >> 16) & 0xFF) * dim / 255u);
        u32 g = (((packed_color >> 8) & 0xFF) * dim / 255u);
        u32 b = ((packed_color & 0xFF) * dim / 255u);
        packed_color = a | (r << 16) | (g << 8) | b;
        {
            u32 fa = fog_oargb & 0xFF000000u;
            u32 fr = (((fog_oargb >> 16) & 0xFF) * dim / 255u);
            u32 fg = (((fog_oargb >> 8) & 0xFF) * dim / 255u);
            u32 fb = ((fog_oargb & 0xFF) * dim / 255u);
            fog_oargb = fa | (fr << 16) | (fg << 8) | fb;
        }
    }


    vc->key = triKey;
    vc->argb = packed_color;
    vc->oargb = fog_oargb;
    vc->u = (src->u - sEC_uls) * sEC_uShiftMul * sEC_invTexW;
    vc->v = (src->v - sEC_ult) * sEC_vShiftMul * sEC_invTexH;
}

static DC_TRI_SECTION void emit_triangle_fast(LoadedVertex* v0, LoadedVertex* v1, LoadedVertex* v2) {
#ifdef DC_PIXEL_TRACE
    /* -DDC_PIXEL_TRACE -DDC_PX=x -DDC_PY=y (framebuffer pixels): print every triangle drawn over that
       pixel in frame 200, with its material and the three vertices' shade colours. */
    int sPixHit = 0;
#ifdef DC_TEST_FREEZE_AT
    extern u32 gDcTestPlayFrames; /* a frozen comparison frame: trace once the game is at rest */
#ifdef DC_PIXEL_RANGE /* or every frame of the last DC_PIXEL_RANGE before the freeze (motion) */
    if (gDcTestPlayFrames + DC_PIXEL_RANGE >= DC_TEST_FREEZE_AT && gDcTestPlayFrames <= DC_TEST_FREEZE_AT) {
        printf("PIXFRAME f%u\n", (unsigned)gDcTestPlayFrames);
#else
    if (gDcTestPlayFrames == DC_TEST_FREEZE_AT + 20) {
#endif
#else
    if (sDbgFrameNo == 200) {
#endif
        float ax = v0->screen_x, ay = v0->screen_y, bx = v1->screen_x, by = v1->screen_y;
        float cx = v2->screen_x, cy = v2->screen_y, px = DC_PX, py = DC_PY;
        float e0 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
        float e1 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
        float e2 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);

        if ((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0)) {
            sPixHit = 1;
            printf("PIXENV env %02X%02X%02X%02X\n", (int)(sEnvColor[0] * 255), (int)(sEnvColor[1] * 255),
                   (int)(sEnvColor[2] * 255), (int)(sEnvColor[3] * 255));
            printf("PIXEL dl %08X cm %08X%08X oml %08X geo %08X t0 %08X %d/%d prim %02X%02X%02X%02X list %d tr %d "
                   "z %.5f shade %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X fog %d vtx %08X p %.3f,%.3f,%.5f %.3f,%.3f,%.5f %.3f,%.3f,%.5f\n",
                   (unsigned)sDbgLastDl, (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode, (unsigned)sOtherModeL,
                   (unsigned)sGeometryMode, (unsigned)sTiles[0].texAddr, sTiles[0].fmt, sTiles[0].siz,
                   (int)(sPrimColor[0] * 255), (int)(sPrimColor[1] * 255), (int)(sPrimColor[2] * 255),
                   (int)(sPrimColor[3] * 255), sPvrCurrentList, sTrBuffering, (double)v0->inv_w,
                   v0->color.r, v0->color.g, v0->color.b, v0->color.a, v1->color.r, v1->color.g,
                   v1->color.b, v1->color.a, v2->color.r, v2->color.g, v2->color.b, v2->color.a,
                   v0->fog, (unsigned)sDbgLastVtx, (double)v0->screen_x, (double)v0->screen_y, (double)v0->inv_w, (double)v1->screen_x, (double)v1->screen_y, (double)v1->inv_w, (double)v2->screen_x, (double)v2->screen_y, (double)v2->inv_w);
        }
    }
#endif
#ifdef DC_BOOT_TRACE
    if ((sDbgFrameNo % 100) == 0) {
        float ax = v1->screen_x - v0->screen_x, ay = v1->screen_y - v0->screen_y;
        float bx = v2->screen_x - v0->screen_x, by = v2->screen_y - v0->screen_y;
        float area = 0.5f * fabsf(ax * by - ay * bx);
        if (area > 40000.0f) {
            printf("BIGTRI f%u area %.0f list %d ortho %d ztest %d zw %d blend %d tr %d v0 %.0f,%.0f c %02X%02X%02X%02X z %.5f vtx %08X dl %08X geo %08X tex %d doAdd %d fogConst %d fog %d comb %08X%08X\n",
                   (unsigned)sDbgFrameNo, (double)area, (int)sPvrCurrentList, (int)sIsOrtho, (int)sDepthTestEnabled, (int)sDepthWriteEnabled,
                   (int)sBlendingEnabled, (int)sTrBuffering, (double)v0->screen_x, (double)v0->screen_y, v0->color.a,
                   v0->color.r, v0->color.g, v0->color.b, (double)v0->inv_w, (unsigned)sDbgLastVtx, (unsigned)sDbgLastDl,
                   (unsigned)sGeometryMode, (sCurrentboundTexture != NULL && sCurrentboundTexture->id != 0), sDoAdd,
                   sEC_fogConst, v0->fog, (unsigned)(sCombineMode >> 32), (unsigned)sCombineMode);
        }
    }
#endif
    sDbgEmits++;
    /* The emit cache's rebuild derives sDoAdd (get_combiner_color), and sDoAdd decides the
       header's offset-colour enable: rebuild first, or the first triangle after a combiner
       change goes out under the old header. Seen on Fierce Deity's chest flare, a
       lerp(ENV, PRIM, TEXEL0) quad drawn as tex*(PRIM-ENV) + ENV: one triangle lost the
       +ENV offset and came out blue. Resolving the texture comes first, since it can turn the
       texture recolour on or off, and that changes sDoAdd too. */
    if (sPvrNeedHeader) {
        sTriSetupOk = sInvisOk = 0;
        pvr_resolve_rendertile();
    }
    if (sEmitCacheDirty) emit_cache_rebuild();
    pvr_ensure_header();
#ifdef DC_PIXEL_TRACE
    if (sPixHit)
        printf("PIXHDR doadd %d shadeadd %d hdrTex.oargb_en %d fogconst %d bound %p hdrTexId %p\n", (int)sDoAdd,
               (int)sShadeAdd, (int)sPvrHdrTex.m0.oargb_en, sEC_fogConst, (void*)sCurrentboundTexture,
               (void*)sPvrHdrTexId);
#endif
#if defined(DC_NO_TRI_SETUP) || defined(DC_PIXEL_TRACE)
    sTriSetupOk = sInvisOk = 0;
#endif
    if (!sTriSetupOk) tri_setup_build();
    if (sTS.adv2D)
        s2DDepth += OVERLAY_Z_STEP;
    else if (sTS.advSky)
        if (sSkyZ < 1.0e-5f) sSkyZ *= 1.0f + 1.0f / 4096.0f; /* keep submission order under TR autosort */
#if !defined(DC_PIXEL_TRACE) && !defined(DC_EMIT_GENERAL) && !defined(DC_PROFILE)
    /* The common case first, before the general path's twenty state reads: straight to the PVR
       (no buffered list, two-texture pass, constant depth or decal offset), only the cache
       lookup, the depth and the store-queue write per vertex (tri_setup_build decides fastOk). */
    if (sTS.fastOk && !(sPtBuffering | sTrBuffering)) {
        const float zscale = sTS.zscale;
        const u32 triKey = sTS.triKey;
        LoadedVertex* const srcs[3] = { v0, v1, v2 };

#ifdef DC_EMIT_STATS
        gDcEs[0]++;
#endif
        for (int i = 0; i < 3; i++) {
            LoadedVertex* const src = srcs[i];
            const u32 vidx = (u32)(src - sVertexBuffer);
            EmitVtxCache tmp;
            EmitVtxCache* vc = &tmp;

#ifndef DC_NO_EVC
            if (vidx < (u32)UCODE_MAX_VERTS) {
                vc = &sEVC[vidx];
                if (vc->key != triKey) evc_fill(src, vc, triKey);
            } else
#endif
                evc_fill(src, vc, triKey);
            float pvr_z = src->inv_w * zscale;
            if (pvr_z < 0.0000001f) pvr_z = 0.0000001f;
            if (pvr_z > max_z) max_z = pvr_z;
            if (pvr_z > sFrameMaxZ) sFrameMaxZ = pvr_z;
            dc_fast_t* const dst = (dc_fast_t*)pvr_dr_target(sDrState);
            dst->vert.x = src->screen_x;
            dst->vert.y = src->screen_y;
            dst->vert.z = pvr_z;
            dst->texture.u = vc->u;
            dst->texture.v = vc->v;
            dst->color.packed = vc->argb;
            dst->oargb = vc->oargb;
            dst->flags = (i == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
            pvr_dr_commit(dst);
        }
        sPvrFrameBytes += 96;
        return;
    }
#endif
    float uls = sEC_uls;
    float ult = sEC_ult;
    int shade_const = sEC_shadeConst;

    const int damage = sTS.damage;
    const int affine = sEC_combAffine;
    const int envMul = sTS.envMul;
    const int morpha = sTS.morpha;
    const int untexFog = sTS.untexFog;
    const u32 dim = sTS.dim;
    const int zconstOn = sTS.zmode != 0;
    const float zconst = sTS.zmode == 1 ? s2DDepth * 1e6f : (sTS.zmode == 2 ? sSkyZ : 0.0f);
    const float zscale = sTS.zscale;
    const float zbias = sTS.zbias;
    const int mtexState = sTS.mtexState;
    const u8 mtBaseInv = sTS.mtBaseInv;
    const int mtSky = sTS.mtSky, mtSilInTex1 = sTS.mtSilInTex1;
#ifdef DC_PROFILE
    if (!affine && !shade_const) PROF_CAND_WHY(WHY_NONAFFINE);
    if (mtexState) PROF_CAND_WHY(WHY_MTEX);
    if (zconstOn) PROF_CAND_WHY(WHY_ZCONST);
    if (sPtBuffering) PROF_CAND_WHY(WHY_PT);
    if (sTrBuffering) PROF_CAND_WHY(WHY_TR);
    if (damage || morpha || untexFog || dim < 255u || sVisMonoCur || zbias > 0.0f) PROF_CAND_WHY(WHY_OTHER);
#endif
    const u32 triKey = sTS.triKey;

    LoadedVertex* srcs[3] = { v0, v1, v2 };
    /* Decals (ZMODE_DEC): the N64 passes a decal pixel when its depth is within the polygon's
       own depth slope (deltaZ) of the stored depth, which is generous on ground seen at a
       grazing angle. A fixed 1% nudge in 1/w passed on some triangles and failed on others of
       the same decal layer (Romani Ranch's grass: triangle-shaped bands that shifted as the
       camera moved). Add the triangle's 1/w change over ~1.5 pixels as well, like a slope-
       scaled polygon offset. */
    float zslope = 0.0f;
    if (zbias > 0.0f && !zconstOn) {
        const float ax = v1->screen_x - v0->screen_x, ay = v1->screen_y - v0->screen_y;
        const float bx = v2->screen_x - v0->screen_x, by = v2->screen_y - v0->screen_y;
        const float az = v1->inv_w - v0->inv_w, bz = v2->inv_w - v0->inv_w;
        const float det = ax * by - ay * bx;

        if (fabsf(det) > 1e-3f) {
            const float dzdx = (az * by - bz * ay) / det, dzdy = (bz * ax - az * bx) / det;

            zslope = 1.5f * (fabsf(dzdx) + fabsf(dzdy)) * zscale;
        }
    }
#if !defined(DC_PIXEL_TRACE) && !defined(DC_EMIT_GENERAL)
    /* The common case: straight to the PVR (no buffered list, two-texture pass, constant depth
       or decal offset). Only the cache lookup, the depth and the store-queue write per vertex;
       everything else is per state (evc_fill). -DDC_EMIT_GENERAL turns it off. */
#ifdef DC_EMIT_STATS
    gDcEs[(mtexState ? 1 : 0) + (sPtBuffering ? 2 : 0) + (sTrBuffering ? 4 : 0) + (zconstOn ? 8 : 0) + ((zbias > 0.0f) ? 16 : 0)]++;
#endif
    if (!mtexState && !sPtBuffering && !sTrBuffering && !zconstOn && !(zbias > 0.0f)) {
        for (int i = 0; i < 3; i++) {
            LoadedVertex* const src = srcs[i];
            const u32 vidx = (u32)(src - sVertexBuffer);
            EmitVtxCache tmp;
            EmitVtxCache* vc = &tmp;

#ifndef DC_NO_EVC
            if (vidx < (u32)UCODE_MAX_VERTS) {
                vc = &sEVC[vidx];
                if (vc->key != triKey) evc_fill(src, vc, triKey);
            } else
#endif
                evc_fill(src, vc, triKey);
            float pvr_z = src->inv_w * zscale;
            if (pvr_z < 0.0000001f) pvr_z = 0.0000001f;
            if (pvr_z > max_z) max_z = pvr_z;
            if (pvr_z > sFrameMaxZ) sFrameMaxZ = pvr_z;
            dc_fast_t* const dst = (dc_fast_t*)pvr_dr_target(sDrState);
            dst->vert.x = src->screen_x;
            dst->vert.y = src->screen_y;
            dst->vert.z = pvr_z;
            dst->texture.u = vc->u;
            dst->texture.v = vc->v;
            dst->color.packed = vc->argb;
            dst->oargb = vc->oargb;
            dst->flags = (i == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
            pvr_dr_commit(dst);
        }
        sPvrFrameBytes += 96;
        return;
    }
#endif
    for (int i = 0; i < 3; i++) {
        LoadedVertex* src = srcs[i];
        const u32 vidx = (u32)(src - sVertexBuffer);
        EmitVtxCache* vc = (vidx < (u32)UCODE_MAX_VERTS) ? &sEVC[vidx] : NULL;
        uint32_t fog_oargb;
        u32 packed_color;
        float tu, tv;

#ifdef DC_NO_EVC
        vc = NULL;
#endif
        if (vc && vc->key == triKey) {
#ifdef DC_PERF
            gDcEvcHit++;
#endif
            packed_color = vc->argb;
            fog_oargb = vc->oargb;
            tu = vc->u;
            tv = vc->v;
        } else {
            EmitVtxCache tmp;
            EmitVtxCache* const c = vc ? vc : &tmp;

#ifdef DC_PERF
            gDcEvcMiss++;
#endif
            evc_fill(src, c, triKey);
            packed_color = c->argb;
            fog_oargb = c->oargb;
            tu = c->u;
            tv = c->v;
        }

#ifdef DC_PIXEL_TRACE
        if (sPixHit) printf("PIXOUT v%d argb %08X oargb %08X uv %.3f,%.3f evc %d\n", i, (unsigned)packed_color,
                            (unsigned)fog_oargb, (double)tu, (double)tv, (int)(vc != NULL && vc->key == triKey));
#endif
        float pvr_z;
        if (zconstOn) {
            pvr_z = zconst;
        } else {
            pvr_z = src->inv_w * zscale;
            if (pvr_z < 0.0000001f) pvr_z = 0.0000001f;
        }
        if (zbias > 0.0f)
            pvr_z += pvr_z * zbias + zslope;
        u8 do_mtex = 0;
        /* The combiner alpha with both texels substituted by 1: whatever is left is
           the NON-texture factor -- vertex (shade) alpha, prim alpha, env alpha --
           and on the N64 it multiplies the texel lerp. The two-texture path below
           replaces the alpha with the blend weight, so that factor was dropped:
           the Gerudo Valley waterfall spray (alpha = lerp(T0,T1,env) * SHADE, with
           the fan's top vertices at alpha 0) drew as a hard-edged sheet instead of
           fading out (HW probe 2026-09-11). Scaled back in below, both passes. */
        u32 comb_a = (packed_color >> 24) & 0xFF;
        /* Buffer pass 2 vertex for multi-texture blend (tile 1) */
        if (mtexState && sMultiTexVertCount < MAX_MTX_VERTS) {
            do_mtex = 1;
            u8 mt_blend_a_inv = mtBaseInv;
            if (mtSky)
                pvr_z /= 1000.0f;
            else
                mt_blend_a_inv = (u8)((mt_blend_a_inv * comb_a + 127u) / 255u);
            /* The base pass samples tile 0 only. When the silhouette is in tile 1
               (see mtx_mask_is_tex1) tile 0 is the detail noise, which covers its
               whole tile, so this pass would paint a solid block -- the gold
               skulltula token's flame did exactly that. Pass B of the stencil
               chain draws the silhouette with this same color, so hand the shape
               to it and let the base pass contribute nothing. */
            if (mtSilInTex1)
                mt_blend_a_inv = 0;
            if (!sProdMulPass) /* a product pass multiplies: the base keeps its own alpha */
                packed_color = (packed_color & 0x00ffffff) | (mt_blend_a_inv << 24);
        }

        if (sPtBuffering && sPtVertCount < MAX_PT_VERTS) {
            MtxVert* mv = &sPtVerts[sPtVertCount++];
            mv->x = src->screen_x;
            mv->y = src->screen_y;
            mv->z = pvr_z;
            if (pvr_z > sFrameMaxZ) sFrameMaxZ = pvr_z;
            mv->u = tu;
            mv->v = tv;
            mv->argb = packed_color;
            mv->oargb = fog_oargb;
        } else if (sTrBuffering) {
            if (sTrVertCount < MAX_TR_VERTS) {
                MtxVert* mv = &sTrVerts[sTrVertCount++];
                mv->x = src->screen_x;
                mv->y = src->screen_y;
                mv->z = pvr_z;
                if (pvr_z > sFrameMaxZ) sFrameMaxZ = pvr_z;
                mv->u = tu;
                mv->v = tv;
                mv->argb = packed_color;
                mv->oargb = fog_oargb;
            }
            /* else: TR buffer full -> drop this vert (degraded frame; never OP). */
        } else {
            dc_fast_t* dst = (dc_fast_t *)pvr_dr_target(sDrState);
            dst->vert.x = src->screen_x;  /* already PVR-ready from VTX time */
            dst->vert.y = src->screen_y;
            dst->vert.z = pvr_z;
            if (pvr_z > max_z) max_z = pvr_z;
            if (pvr_z > sFrameMaxZ) sFrameMaxZ = pvr_z;
            dst->texture.u = tu;
            dst->texture.v = tv;
            dst->color.packed = packed_color;
            dst->oargb = fog_oargb;
            dst->flags = (i == 2) ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
            pvr_dr_commit(dst);
            sPvrFrameBytes += 32;
        }

        /* Buffer pass 2 vertex for multi-texture blend (tile 1) */
        //if (sMultiTexEnabled && sDepthWriteEnabled &&
          //  (sTiles[1].texDirty ? (resolve_tile_texture(1), 1) : 1) &&
            //sTiles[1].texture != NULL && sMultiTexVertCount < MAX_MTX_VERTS) {
        if (do_mtex) {
            static float mt_inv_t1W, mt_inv_t1H;
            static float mt_uls1, mt_ult1;
            static float mt_u1_shift, mt_v1_shift;
            static u8 mt_blend_a;
            if (i == 0) {
                mtx_ensure_batch();
                int t1_shifts = sTiles[1].shifts;
                int t1_shiftt = sTiles[1].shiftt;
                mt_u1_shift = 1.0f;
                mt_v1_shift = 1.0f;
                if (t1_shifts > 0 && t1_shifts < 11)
                    mt_u1_shift = 1.0f / (float)(1 << t1_shifts);
                else if (t1_shifts >= 11)
                    mt_u1_shift = (float)(1 << (16 - t1_shifts));
                if (t1_shiftt > 0 && t1_shiftt < 11)
                    mt_v1_shift = 1.0f / (float)(1 << t1_shiftt);
                else if (t1_shiftt >= 11)
                    mt_v1_shift = (float)(1 << (16 - t1_shiftt));

                mt_uls1 = sTiles[1].uls / 4.0f - 0.5f;
                mt_ult1 = sTiles[1].ult / 4.0f - 0.5f;

                float t1_us, t1_vs;
                get_texture_uv_scale(sTiles[1].texture, &t1_us, &t1_vs);
                int t1_w = sTiles[1].width > 0 ? sTiles[1].width : 1;
                int t1_h = sTiles[1].height > 0 ? sTiles[1].height : 1;
                mt_inv_t1W = t1_us / (float)t1_w;
                mt_inv_t1H = t1_vs / (float)t1_h;

                /* Use prim_lod_frac as blend alpha when combiner uses it,
                   otherwise fall back to env_alpha */
                float blend_f = (sPrimLodFrac > 0.001f) ? sPrimLodFrac : sEnvColor[3];
                if (sDrawingSkybox)
                    blend_f = sPrimColor[3];
                /* Lerp form: this is pass 2's weight f (base carries 1-f).
                   Flame form (stencil chain): it is the SILHOUETTE pass's alpha.
                   The N64 alpha is  sil - f * (1 - detail) , i.e. the silhouette
                   at weight 1 less a noise-dependent bite of up to f; its mean
                   over the noise is sil * (1 - f/2). Weighting the silhouette by
                   f itself (as before) drew every flame-form effect at half the
                   strength the math gives for f = 1/2 -- the fishing pond's
                   stream-inlet foam ring, prim alpha 50, all but vanished
                   (HW probe 2026-09-11: geometry and alpha exactly as computed). */
                float w = mtx_needs_stencil() ? (1.0f - 0.5f * blend_f) : blend_f;
                mt_blend_a = (u8)(w * 255.0f);
            }

            float mt_u = (src->u - mt_uls1) * mt_u1_shift;
            float mt_v = (src->v - mt_ult1) * mt_v1_shift;

            MtxVert* mv = &sMultiTexVerts[sMultiTexVertCount++];
            mv->x = src->screen_x;
            mv->y = src->screen_y;
            mv->z = pvr_z;
            mv->u = mt_u * mt_inv_t1W;
            mv->v = mt_v * mt_inv_t1H;
            mv->u0 = tu;   /* tile 0 UVs for mask passes */
            mv->v0 = tv;
            if (sProdMulPass) {
                /* DESTCOLOR x tile 1; pass 3 reads the fog amount from oargb's alpha */
                mv->argb = 0xFFFFFFFFu;
                mv->oargb = fog_oargb & 0xFF000000u;
            } else {
                u32 a2 = sDrawingSkybox ? mt_blend_a : (mt_blend_a * comb_a + 127u) / 255u;
                mv->argb = (a2 << 24) | (packed_color & 0x00FFFFFF);
                mv->oargb = fog_oargb;
            }
        }
    }
}


/* General clipper: near plane (z = -w, and w >= NEAR_PLANE) plus an x/y guard band at
   +-CLIP_GUARD*w, Sutherland-Hodgman in clip space. Attributes are linear in clip space,
   so lerping them by the clip-space parameter is perspective-correct. Fills sClipSpare /
   sClipOutv and returns the vertex count (0 if nothing is left). */
typedef struct {
    float x, y, z, w, u, v, r, g, b, a, fog;
} ClipV;

static float clipv_dist(const ClipV* c, int plane) {
    switch (plane) {
        case 0: return c->z + c->w;
        case 1: return c->w - NEAR_PLANE;
        case 2: return CLIP_GUARD * c->w + c->x;
        case 3: return CLIP_GUARD * c->w - c->x;
        case 4: return CLIP_GUARD * c->w + c->y;
        default: return CLIP_GUARD * c->w - c->y;
    }
}

static int clip_polygon(int v0, int v1, int v2) {
    ClipV bufA[16], bufB[16];
    ClipV* in = bufA;
    ClipV* out = bufB;
    int n = 3, idx[3] = { v0, v1, v2 };

    for (int i = 0; i < 3; i++) {
        const float* P = sClipSpace[idx[i]];
        const LoadedVertex* l = &sVertexBuffer[idx[i]];
        ClipV* c = &in[i];
        c->x = P[0]; c->y = P[1]; c->z = P[2]; c->w = P[3];
        c->u = l->u; c->v = l->v;
        c->r = l->color.r; c->g = l->color.g; c->b = l->color.b; c->a = l->color.a;
        c->fog = l->fog;
    }
    /* Scissor planes (see sScisActive), as a*x + b*y + c*w >= 0 in clip space */
    float sp[4][3];
    int nplanes = 6;

    if (sScisActive && sIsOrtho) {
        const float S = SCREEN_SCALE, vsx = sViewportScaleX * S, vtx = sViewportTransX * S;
        const float vsy = sViewportScaleY * S, vty = sViewportTransY * S;

        sp[0][0] = vsx;  sp[0][1] = 0.0f;  sp[0][2] = vtx - (float)sPvrScisX1;
        sp[1][0] = -vsx; sp[1][1] = 0.0f;  sp[1][2] = (float)sPvrScisX2 - vtx;
        sp[2][0] = 0.0f; sp[2][1] = -vsy;  sp[2][2] = vty - (float)sPvrScisY1;
        sp[3][0] = 0.0f; sp[3][1] = vsy;   sp[3][2] = (float)sPvrScisY2 - vty;
        nplanes = 10;
    }
    for (int plane = 0; plane < nplanes && n >= 3; plane++) {
        int m = 0;
        /* MM's microcode does not near-clip; ortho draws can sit past the near plane */
        if (plane == 0 && (sIsOrtho || !DC_NEARCLIP_ON)) continue;
        for (int i = 0; i < n; i++) {
            const ClipV* A = &in[i];
            const ClipV* B = &in[(i + 1) % n];
            float da, db;

            if (plane < 6) {
                da = clipv_dist(A, plane);
                db = clipv_dist(B, plane);
            } else {
                const float* q = sp[plane - 6];

                da = q[0] * A->x + q[1] * A->y + q[2] * A->w;
                db = q[0] * B->x + q[1] * B->y + q[2] * B->w;
            }
            if (da >= 0.0f) {
                out[m++] = *A;
            }
            if ((da >= 0.0f) != (db >= 0.0f) && m < 15) {
                float t = da / (da - db);
                ClipV* o = &out[m++];
                o->x = A->x + t * (B->x - A->x); o->y = A->y + t * (B->y - A->y);
                o->z = A->z + t * (B->z - A->z); o->w = A->w + t * (B->w - A->w);
                o->u = A->u + t * (B->u - A->u); o->v = A->v + t * (B->v - A->v);
                o->r = A->r + t * (B->r - A->r); o->g = A->g + t * (B->g - A->g);
                o->b = A->b + t * (B->b - A->b); o->a = A->a + t * (B->a - A->a);
                o->fog = A->fog + t * (B->fog - A->fog);
            }
        }
        ClipV* tmp = in; in = out; out = tmp;
        n = m;
    }
    if (n < 3) {
        return 0;
    }
    for (int i = 0; i < n; i++) {
        const ClipV* c = &in[i];
        LoadedVertex* o = &sClipSpare[i];
        float iw = shz_invf_fsrra(c->w);
        o->screen_x = (c->x * iw * sViewportScaleX + sViewportTransX) * SCREEN_SCALE;
        o->screen_y = (-c->y * iw * sViewportScaleY + sViewportTransY) * SCREEN_SCALE;
        o->inv_w = iw;
        o->u = c->u; o->v = c->v;
        o->color.r = (u8)(c->r + 0.5f); o->color.g = (u8)(c->g + 0.5f);
        o->color.b = (u8)(c->b + 0.5f); o->color.a = (u8)(c->a + 0.5f);
        o->fog = (u8)(c->fog + 0.5f);
        o->behind = 0;
        o->guard = 0;
        sClipOutv[i] = o;
    }
    return n;
}

/* The RDP interpolates shade (vertex colour, and the fog factor in shade alpha) linearly in
   screen space; only texture coordinates are perspective-corrected. The PVR interpolates
   everything perspective-correctly, so on a large triangle running away from the camera the
   near vertices' colours spread over far more of it than on the N64: a vertex-lit wall beside
   the camera in Ikana Castle came out ~0.6x as bright. Such triangles (1/w varying by more
   than DC_AFF_RATIO, shade not uniform, not small) are split at their screen-space edge midpoints,
   with shade and 1/w averaged linearly and u, v perspective-correctly, until each piece is
   flat enough. */
#ifndef DC_AFFINE_SHADE
#define DC_AFFINE_SHADE 1
#endif
#ifndef DC_AFF_RATIO
#define DC_AFF_RATIO 3.0f /* split while 1/w varies by more than this across a triangle */
#endif
#ifndef DC_AFF_SIZE
#define DC_AFF_SIZE 128.0f /* ... and its bounding box is larger than this (width + height, pixels) */
#endif
static inline int lv_shade_differs(const LoadedVertex* a, const LoadedVertex* b) {
    return a->color.r != b->color.r || a->color.g != b->color.g || a->color.b != b->color.b ||
           a->color.a != b->color.a || a->fog != b->fog;
}

static inline void lv_mid(LoadedVertex* o, const LoadedVertex* a, const LoadedVertex* b) {
    const float s = 1.0f / (a->inv_w + b->inv_w);

    *o = *a;
    o->screen_x = 0.5f * (a->screen_x + b->screen_x);
    o->screen_y = 0.5f * (a->screen_y + b->screen_y);
    o->inv_w = 0.5f * (a->inv_w + b->inv_w);
    o->u = (a->u * a->inv_w + b->u * b->inv_w) * s;
    o->v = (a->v * a->inv_w + b->v * b->inv_w) * s;
    o->color.r = (u8)((a->color.r + b->color.r + 1) >> 1);
    o->color.g = (u8)((a->color.g + b->color.g + 1) >> 1);
    o->color.b = (u8)((a->color.b + b->color.b + 1) >> 1);
    o->color.a = (u8)((a->color.a + b->color.a + 1) >> 1);
    o->fog = (u8)((a->fog + b->fog + 1) >> 1);
}

#ifdef DC_AFFINE_TRACE
static u32 sAffRoots, sAffOut, sAffRootsF, sAffOutF;
#endif
static DC_TRI_SECTION void emit_triangle_n64(LoadedVertex* v0, LoadedVertex* v1, LoadedVertex* v2, int depth) {
#ifdef DC_TEST_NOEMIT /* test only: culling done, nothing sent to the PVR (blank picture), to time emission */
    (void)v0; (void)v1; (void)v2; (void)depth;
    return;
#endif
#if DC_AFFINE_SHADE
    const float a = v0->inv_w, b = v1->inv_w, c = v2->inv_w;
    const float mn = a < b ? (a < c ? a : c) : (b < c ? b : c);
    const float mx = a > b ? (a > c ? a : c) : (b > c ? b : c);

    /* cheap tests first: this runs for every triangle */
    if (mx > DC_AFF_RATIO * mn && mn > 0.0f && depth < 8 && !sIsOrtho &&
        (lv_shade_differs(v0, v1) || lv_shade_differs(v0, v2))) {
        /* the edge whose ends differ most in 1/w */
        const float rab = fmaxf(a, b) / fminf(a, b), rbc = fmaxf(b, c) / fminf(b, c), rca = fmaxf(c, a) / fminf(c, a);
        const float r = fmaxf(rab, fmaxf(rbc, rca));

        {
            const float w = fmaxf(v0->screen_x, fmaxf(v1->screen_x, v2->screen_x)) -
                            fminf(v0->screen_x, fminf(v1->screen_x, v2->screen_x));
            const float h = fmaxf(v0->screen_y, fmaxf(v1->screen_y, v2->screen_y)) -
                            fminf(v0->screen_y, fminf(v1->screen_y, v2->screen_y));

            if (w + h > DC_AFF_SIZE) {
                LoadedVertex m;

#ifdef DC_AFFINE_TRACE
                if (depth == 0) {
                    sAffRoots++;
                }
                sAffOut += 1;
#endif
                /* bisect that edge; both halves keep the winding */
                if (r == rab) {
                    lv_mid(&m, v0, v1);
                    emit_triangle_n64(v0, &m, v2, depth + 1);
                    emit_triangle_n64(&m, v1, v2, depth + 1);
                } else if (r == rbc) {
                    lv_mid(&m, v1, v2);
                    emit_triangle_n64(v0, v1, &m, depth + 1);
                    emit_triangle_n64(v0, &m, v2, depth + 1);
                } else {
                    lv_mid(&m, v2, v0);
                    emit_triangle_n64(v0, v1, &m, depth + 1);
                    emit_triangle_n64(&m, v1, v2, depth + 1);
                }
                return;
            }
        }
    }
#endif
    emit_triangle_fast(v0, v1, v2);
}

/* ==== Automatic display-list culling (DC_AUTOCULL) ===============================
   About two thirds of the triangles an actor-heavy scene sends are off-screen, most of them
   in display lists that are wholly off-screen (Clock Town: 44-59 lists, 1000-1900 triangles a
   frame), and every one of their vertices was transformed and lit first. Rooms carry a
   G_CULLDL bounding box; actor limbs don't. This learns one per static display list:
   - while a list is drawn normally it records the model-space bounds of the vertices it
     loads, where its first G_VTX reads from, and its first command as a signature;
   - it is ruled out for good if it changes the matrix or calls another list, if one of its
     triangles uses a vertex it didn't load, or if a triangle elsewhere uses one it loaded
     (skinned skeletons share vertices between limbs this way);
   - it is ruled out for good if its first G_VTX reads from another address than when it was
     learned (z_skin.c builds skinned bodies, Epona's, in world space every frame into two
     buffers it swaps; a box learned from one went stale as she moved and her body was skipped
     every other frame: the opening's horse flicker);
   - after two clean visible walks, a list whose box is wholly outside one clip plane under
     the current matrix is walked for its state only: G_VTX and triangles are skipped.
   A triangle that later touches a skipped list's vertex slots is dropped and the list is
   ruled out. The table is relearned every 600 frames. -DDC_NO_AUTOCULL turns it off. */
#ifndef DC_NO_AUTOCULL
#define DC_AUTOCULL 1
#else
#define DC_AUTOCULL 0
#endif
#if DC_AUTOCULL
/* -DDC_NO_MTX_CULL: lists that load their own matrices are never culled (as before). */
#ifdef DC_NO_MTX_CULL
#undef DC_NO_MTX_CULL
#define DC_NO_MTX_CULL 1
#else
#define DC_NO_MTX_CULL 0
#endif
typedef struct DlCull {
    uintptr_t dl;        /* key: resolved address of the list */
    u32 sig0, sig1;      /* its first command */
    uintptr_t vtx0;      /* resolved source of its first G_VTX */
    float mn[3], mx[3];  /* model-space bounds of every vertex it loads */
    u16 firstVtx;        /* command index of that G_VTX */
    u8 state;            /* 0 learning, 1 cullable, 2 never */
    u8 seen;             /* clean visible walks */
    u8 hasVtx, hasTri;
    u8 why;              /* DC_PROFILE: what ruled it out (DLWHY_*) */
    u8 hasMtx;           /* loads modelview matrices itself: tested by dlcull_mtx_offscreen */
} DlCull;
#define DLCULL_BITS 11
#define DLCULL_N (1 << DLCULL_BITS)
static DlCull sDlCull[DLCULL_N];
static DC_HOT DlCull* sDlCur;                       /* entry of the list being walked, or NULL */
static DC_HOT int sDlSkipGeo;                       /* walking a culled list: no G_VTX, no triangles */
/* Per vertex slot: the entry whose G_VTX filled it, low bit set if that G_VTX was skipped
   (the slot holds nothing valid). One word so the per-triangle check is three loads. */
static DC_HOT uintptr_t sSlotTag[UCODE_MAX_VERTS];
static u32 sDlCullClearFrame;
#ifdef DC_PROFILE
static u32 sDlCullSkipped, sDlCullSkippedVtx;
#endif

extern GfxPool gGfxPools[2];
static inline int dlcull_in_pool(const void* p) {
    return (uintptr_t)p >= (uintptr_t)&gGfxPools[0] && (uintptr_t)p < (uintptr_t)&gGfxPools[2];
}
static DlCull* dlcull_entry(Gfx* dl) {
    if (dlcull_in_pool(dl)) return NULL; /* this frame's own lists: new addresses every frame */
    const u32 h = ((u32)(uintptr_t)dl >> 3) * 2654435761u >> (32 - DLCULL_BITS);
    for (int k = 0; k < 8; k++) {
        DlCull* e = &sDlCull[(h + k) & (DLCULL_N - 1)];
        if (e->dl == (uintptr_t)dl) {
            if (e->sig0 == dl[0].words.w0 && e->sig1 == dl[0].words.w1) return e;
            memset(e, 0, sizeof(*e)); /* different list at a reused address */
            e->dl = (uintptr_t)dl;
        } else if (e->dl == 0) {
            e->dl = (uintptr_t)dl;
        } else {
            continue;
        }
        e->sig0 = dl[0].words.w0;
        e->sig1 = dl[0].words.w1;
        e->mn[0] = e->mn[1] = e->mn[2] = 1e30f;
        e->mx[0] = e->mx[1] = e->mx[2] = -1e30f;
        return e;
    }
    return NULL;
}
enum { DLWHY_SHARE = 1, DLWHY_MTX, DLWHY_POPMTX, DLWHY_DL, DLWHY_BRANCHZ };
#ifdef DC_PROFILE
#define dlcull_never(e) dlcull_never_why((e), DLWHY_SHARE)
static inline void dlcull_never_why(DlCull* e, int why) {
    if (e) {
        if (e->state != 2) e->why = (u8)why;
        e->state = 2;
    }
}
/* Lookup without inserting, for the profile's report. */
static DlCull* dlcull_find(Gfx* dl) {
    if (dlcull_in_pool(dl)) return NULL;
    const u32 h = ((u32)(uintptr_t)dl >> 3) * 2654435761u >> (32 - DLCULL_BITS);
    for (int k = 0; k < 8; k++) {
        DlCull* e = &sDlCull[(h + k) & (DLCULL_N - 1)];
        if (e->dl == (uintptr_t)dl) return e;
    }
    return NULL;
}
#else
#define dlcull_never_why(e, why) dlcull_never(e)
static inline void dlcull_never(DlCull* e) {
    if (e) e->state = 2;
}
#endif
/* G_VTX while learning: grow the bounds by the loaded vertices. */
static void dlcull_learn_vtx(DlCull* e, int cmdIndex, u32 w0, u32 w1) {
    const int n = (w0 >> 12) & 0xFF;
    const Vtx* src = (const Vtx*)pc_resolve_addr(w1);
    if (e->state != 0 || src == NULL) return;
    if (!e->hasVtx) {
        e->hasVtx = 1;
        e->firstVtx = (u16)cmdIndex;
        e->vtx0 = (uintptr_t)src;
    } else if (cmdIndex == e->firstVtx && (uintptr_t)src != e->vtx0) {
        dlcull_never(e); /* swapped vertex buffers (skinned body): no fixed box */
        return;
    }
    for (int i = 0; i < n; i++) {
        const float x = src[i].v.ob[0], y = src[i].v.ob[1], z = src[i].v.ob[2];
        if (x < e->mn[0]) e->mn[0] = x;
        if (x > e->mx[0]) e->mx[0] = x;
        if (y < e->mn[1]) e->mn[1] = y;
        if (y > e->mx[1]) e->mx[1] = y;
        if (z < e->mn[2]) e->mn[2] = z;
        if (z > e->mx[2]) e->mx[2] = z;
    }
}
/* Is the cullable list wholly outside one clip plane under the current matrix? */
static int dlcull_offscreen(DlCull* e, Gfx* dl) {
    if (sIsOrtho || sPauseMenuNear || sPauseUINear) return 0;
    const u32 vw0 = dl[e->firstVtx].words.w0;
    if (((vw0 >> 24) & 0xFF) != G_VTX) return 0;
    if ((uintptr_t)pc_resolve_addr(dl[e->firstVtx].words.w1) != e->vtx0) {
        dlcull_never(e); /* its vertices come from swapped buffers: the learned box can't be trusted */
        return 0;
    }
    const float* m = (const float*)rsp.MP_matrix; /* column-major, as FTRV uses it */
    u8 andCode = 0x7F;
    for (int c = 0; c < 8 && andCode; c++) {
        const float x = (c & 1) ? e->mx[0] : e->mn[0];
        const float y = (c & 2) ? e->mx[1] : e->mn[1];
        const float z = (c & 4) ? e->mx[2] : e->mn[2];
        const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
        const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
        const float cz = m[2] * x + m[6] * y + m[10] * z + m[14];
        const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
        u8 cr = 0;
        if (cw < 0.0f) cr |= 0x40;
        if (cz > cw) cr |= 0x20;
        if (cz < -cw) cr |= 0x10;
        if (cy > cw) cr |= 0x08;
        if (cy < -cw) cr |= 0x04;
        if (cx > cw) cr |= 0x02;
        if (cx < -cw) cr |= 0x01;
        andCode &= cr;
    }
    return andCode != 0;
}
/* The same test for a list that loads its own modelview matrices (skinned limbs: each bone's
   matrix comes from a per-frame table, and triangles join vertices of different bones, so no
   single model-space box fits). Every vertex batch's box, under the matrix in force for it,
   must be outside one common clip plane; then every triangle is. The boxes are taken from the
   vertices each time (a few compares a vertex, against ~270 cycles to transform and light
   one), and a visible list usually fails on its first batch. */
static int dlcull_mtx_offscreen(Gfx* dl) {
    if (sIsOrtho || sPauseMenuNear || sPauseUINear) return 0;
    float mpBuf[16] __attribute__((aligned(8)));
    const float* m = (const float*)rsp.MP_matrix;
    u8 andCode = 0x7F;
    for (int i = 0; i < 1024; i++) {
        const u32 w0 = dl[i].words.w0, w1 = dl[i].words.w1;
        const u8 cmd = (w0 >> 24) & 0xFF;
        if (cmd == G_ENDDL) return andCode != 0x7F && andCode != 0;
        if (cmd == G_MTX) {
            const Mtx* mtx = (const Mtx*)pc_resolve_addr(w1);
            if (!mtx) return 0;
            mtx_mul((float(*)[4])mpBuf, (const float(*)[4])mtx->m, rsp.P_matrix);
            m = mpBuf;
        } else if (cmd == G_VTX) {
            const int n = (w0 >> 12) & 0xFF;
            const Vtx* src = (const Vtx*)pc_resolve_addr(w1);
            if (!src || n == 0) return 0;
            int mn[3] = { 32767, 32767, 32767 }, mx[3] = { -32768, -32768, -32768 };
            for (int k = 0; k < n; k++) {
                for (int a = 0; a < 3; a++) {
                    const int v = src[k].v.ob[a];
                    if (v < mn[a]) mn[a] = v;
                    if (v > mx[a]) mx[a] = v;
                }
            }
            u8 code = 0x7F;
            for (int c = 0; c < 8 && code; c++) {
                const float x = (float)((c & 1) ? mx[0] : mn[0]);
                const float y = (float)((c & 2) ? mx[1] : mn[1]);
                const float z = (float)((c & 4) ? mx[2] : mn[2]);
                const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
                const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
                const float cz = m[2] * x + m[6] * y + m[10] * z + m[14];
                const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
                u8 cr = 0;
                if (cw < 0.0f) cr |= 0x40;
                if (cz > cw) cr |= 0x20;
                if (cz < -cw) cr |= 0x10;
                if (cy > cw) cr |= 0x08;
                if (cy < -cw) cr |= 0x04;
                if (cx > cw) cr |= 0x02;
                if (cx < -cw) cr |= 0x01;
                code &= cr;
            }
            andCode &= code;
            if (!andCode) return 0;
        } else if (cmd == G_DL || cmd == G_BRANCH_Z || cmd == G_POPMTX || cmd == G_CULLDL) {
            return 0; /* not a list this test was learned for */
        }
    }
    return 0;
}
#endif

#ifdef DC_PROFILE
/* Why triangles are dropped before drawing (fast path), printed every 300 frames. */
static DC_HOT struct { u32 in, off, offroom, behind, back, drawn, clipped, wholeOffTris, wholeOffDls, dls; } sTriCull;
/* Wholly off-screen lists that autocull did not skip, triangles by reason: 0 no entry (this
   frame's own list or table full), 1-5 ruled out (DLWHY_*), 6 learning, 7 cullable but its
   box was not outside one plane. */
static u32 sOffWhyTris[8], sOffWhyDls[8];
/* Per display-list call (innermost): its own triangles and how many were off-screen, to see
   how much a whole-DL bounds test could skip. */
static u32 sDlIn[18], sDlOff[18];
static DC_HOT int sDlDepth;
#define TRICULL(f) (sTriCull.f++)
#else
#define TRICULL(f) ((void)0)
#endif
#ifdef DC_EMIT_STATS
/* -DDC_EMIT_STATS (test): emit_triangle_fast calls by path (bit 1 two-texture, 2 PT buffered,
   4 TR buffered, 8 constant depth, 16 decal offset; 0 = the fast path), headers, rebuilt texture
   headers and evc_fill calls, every 300 frames */
u32 gDcEs[32], gDcEsHdr, gDcEsRebuild, gDcEsEvc, gDcEsResolve, gDcEsResolveSame;
u32 gDcEsPairs, gDcEsPairsFast, gDcEsPairsQuad;
#endif
#ifdef DC_RUN_STATS
#define RS_MAXSIG 24
static char sRsSig[RS_MAXSIG * 3 + 1];
static int sRsLen, sRsPool, sRsCmds;
typedef struct { char sig[RS_MAXSIG * 3 + 1]; u32 n, cmds; u8 pool; } RsEntry;
static RsEntry sRsTab[512];
static u32 sRsRuns[2], sRsRunCmds[2];
void DcRunStats_Cmd(int isState, u8 cmd, int pool) {
    if (isState) {
        if (sRsLen == 0) sRsPool = pool;
        if (sRsLen < RS_MAXSIG) {
            static const char hx[] = "0123456789ABCDEF";
            sRsSig[sRsLen * 3] = hx[cmd >> 4];
            sRsSig[sRsLen * 3 + 1] = hx[cmd & 15];
            sRsSig[sRsLen * 3 + 2] = ' ';
            sRsSig[sRsLen * 3 + 3] = 0;
        }
        sRsLen++;
        return;
    }
    if (sRsLen == 0) return;
    sRsRuns[sRsPool]++;
    sRsRunCmds[sRsPool] += (u32)sRsLen;
    {
        u32 h = 2166136261u;
        for (const char* c = sRsSig; *c; c++) h = (h ^ (u8)*c) * 16777619u;
        h = (h ^ (u32)sRsPool) * 16777619u;
        for (int k = 0; k < 8; k++) {
            RsEntry* e = &sRsTab[(h + k) & 511];
            if (e->n == 0) { memcpy(e->sig, sRsSig, sizeof(e->sig)); e->pool = (u8)sRsPool; }
            if (e->pool == sRsPool && strcmp(e->sig, sRsSig) == 0) { e->n++; e->cmds += (u32)sRsLen; break; }
        }
    }
    sRsLen = 0;
    sRsSig[0] = 0;
}
static void DcRunStats_Report(void) {
    static u32 sF;
    if (++sF < 300) return;
    printf("RUNSTATS per frame: static runs %u (%u cmds), pool runs %u (%u cmds)\n", (unsigned)(sRsRuns[0] / 300),
           (unsigned)(sRsRunCmds[0] / 300), (unsigned)(sRsRuns[1] / 300), (unsigned)(sRsRunCmds[1] / 300));
    for (int t = 0; t < 12; t++) {
        RsEntry* best = NULL;
        for (int k = 0; k < 512; k++) if (sRsTab[k].n && (!best || sRsTab[k].cmds > best->cmds)) best = &sRsTab[k];
        if (!best) break;
        printf("RUNSIG %s n %u/frame cmds %u/frame: %s\n", best->pool ? "pool  " : "static", (unsigned)(best->n / 300),
               (unsigned)(best->cmds / 300), best->sig);
        best->n = 0;
    }
    memset(sRsTab, 0, sizeof(sRsTab));
    sRsRuns[0] = sRsRuns[1] = sRsRunCmds[0] = sRsRunCmds[1] = 0;
    sF = 0;
}
#endif
/* draw_alpha_zero for triangles; ortho (2D) triangles are left alone */
static int tri_draw_invisible(void) {
    return !sIsOrtho && draw_alpha_zero();
}
#ifdef DC_PROFILE
static u32 sInvisTris;
#endif

static DC_TRI_SECTION void push_triangle(int v0, int v1, int v2) {
    PROF_BEGIN(sPF_Tri);
    DBG_TRICOUNT(sDbgTriIn++);
    TRICULL(in);
#ifdef DC_PROFILE
    sDlIn[sDlDepth]++;
#endif
    if (v0 >= UCODE_MAX_VERTS || v1 >= UCODE_MAX_VERTS || v2 >= UCODE_MAX_VERTS || v0 < 0 || v1 < 0 || v2 < 0) {
        PROF_END(sPF_Tri);
        return;
    }

#if DC_AUTOCULL
    {
        const uintptr_t cur = (uintptr_t)sDlCur;
        const uintptr_t t0 = sSlotTag[v0], t1 = sSlotTag[v1], t2 = sSlotTag[v2];
        if (((t0 ^ cur) | (t1 ^ cur) | (t2 ^ cur)) != 0) { /* vertices shared across lists */
            dlcull_never((DlCull*)(t0 & ~(uintptr_t)1));
            dlcull_never((DlCull*)(t1 & ~(uintptr_t)1));
            dlcull_never((DlCull*)(t2 & ~(uintptr_t)1));
            dlcull_never(sDlCur);
            if ((t0 | t1 | t2) & 1) { /* from a skipped G_VTX: nothing valid there */
                PROF_END(sPF_Tri);
                return;
            }
        }
        if (sDlCur && !sDlCur->hasTri) sDlCur->hasTri = 1;
    }
#endif
    if (!sInvisOk) {
        sInvis = (u8)tri_draw_invisible();
        sInvisOk = 1;
    }
    if (sInvis) {
#ifdef DC_PROFILE
        sInvisTris++;
#endif
        PROF_END(sPF_Tri);
        return;
    }
    LoadedVertex* vert0 = &sVertexBuffer[v0];
    LoadedVertex* vert1 = &sVertexBuffer[v1];
    LoadedVertex* vert2 = &sVertexBuffer[v2];
#ifdef DC_CC_TRACE
    {
        static u32 sSeen[1024][2];
        static int sSeenN;
        u32 a = sTiles[G_TX_RENDERTILE].texAddr, cm = (u32)sCombineMode, k;

        for (k = 0; k < (u32)sSeenN; k++) if (sSeen[k][0] == a && sSeen[k][1] == cm) break;
        if (k == (u32)sSeenN && sSeenN < 1024) {
            const __typeof__(sTiles[0])* t = &sTiles[G_TX_RENDERTILE];
            sSeen[sSeenN][0] = a;
            sSeen[sSeenN][1] = cm;
            sSeenN++;
            printf("TRITEX f%u comb %08X%08X tex %08X fmt%u siz%u %dx%d cms%u cmt%u masks%u maskt%u shifts%u shiftt%u "
                   "uls%u ult%u lrs%u lrt%u | uv %.2f,%.2f %.2f,%.2f %.2f,%.2f | prim %02X%02X%02X%02X env %02X%02X%02X%02X "
                   "a %u %u %u recolor %u bound %p t1 %08X fmt%u siz%u blend%d geo %08X oml %08X\n",
                   (unsigned)sDbgFrameNo, (unsigned)(sCombineMode >> 32), (unsigned)cm, (unsigned)a, (unsigned)t->fmt,
                   (unsigned)t->siz, t->width, t->height, (unsigned)t->cms, (unsigned)t->cmt, (unsigned)t->masks,
                   (unsigned)t->maskt, (unsigned)t->shifts, (unsigned)t->shiftt, (unsigned)t->uls, (unsigned)t->ult,
                   (unsigned)t->lrs, (unsigned)t->lrt, (double)vert0->u, (double)vert0->v, (double)vert1->u,
                   (double)vert1->v, (double)vert2->u, (double)vert2->v, (int)(sPrimColor[0] * 255), (int)(sPrimColor[1] * 255),
                   (int)(sPrimColor[2] * 255), (int)(sPrimColor[3] * 255), (int)(sEnvColor[0] * 255), (int)(sEnvColor[1] * 255),
                   (int)(sEnvColor[2] * 255), (int)(sEnvColor[3] * 255), vert0->color.a, vert1->color.a, vert2->color.a,
                   (unsigned)(sTexRecolor != 0), (void*)sCurrentboundTexture, (unsigned)sTiles[1].texAddr,
                   (unsigned)sTiles[1].fmt, (unsigned)sTiles[1].siz, sBlendingEnabled, (unsigned)sGeometryMode,
                   (unsigned)sOtherModeL);
        }
    }
#endif

    uint8_t c0 = sVertexClipCodes[v0];
    uint8_t c1 = sVertexClipCodes[v1];
    uint8_t c2 = sVertexClipCodes[v2];

    // Trivial reject - all vertices outside same frustum plane
    // Only check X/Y planes (0x0F); Z handled by behindCount below
    if ((c0 & c1 & c2) & 0x0F) {
        TRICULL(off);
#ifdef DC_PROFILE
        if (sProfInRoom) sTriCull.offroom++;
        sDlOff[sDlDepth]++;
#endif
        PROF_END(sPF_Tri);
        return;
    }

    int behindCount = vert0->behind + vert1->behind + vert2->behind;
    // 
    if (behindCount == 3) {
        TRICULL(behind);
        PROF_END(sPF_Tri);
        return;
    }

    int scisCross = 0;
    if (sScisActive && sIsOrtho) {
        float x0 = (float)sPvrScisX1, x1 = (float)sPvrScisX2, y0 = (float)sPvrScisY1, y1 = (float)sPvrScisY2;
        float minx = fminf(vert0->screen_x, fminf(vert1->screen_x, vert2->screen_x));
        float maxx = fmaxf(vert0->screen_x, fmaxf(vert1->screen_x, vert2->screen_x));
        float miny = fminf(vert0->screen_y, fminf(vert1->screen_y, vert2->screen_y));
        float maxy = fmaxf(vert0->screen_y, fmaxf(vert1->screen_y, vert2->screen_y));

        if (maxx <= x0 || minx >= x1 || maxy <= y0 || miny >= y1) {
            PROF_END(sPF_Tri);
            return; /* wholly outside the scissor */
        }
        scisCross = (minx < x0 || maxx > x1 || miny < y0 || maxy > y1);
    }

    if (behindCount == 0 && !(vert0->guard | vert1->guard | vert2->guard) && !scisCross) {
        // --- Fast path: no clipping needed   ---
        // Backface cull using pre-transformed screen coords (no inv_w needed).
        // Screen-space cross has flipped sign vs NDC due to Y negation.
        const float dx1 = vert0->screen_x - vert1->screen_x;
        const float dy1 = vert0->screen_y - vert1->screen_y;
        const float dx2 = vert2->screen_x - vert1->screen_x;
        const float dy2 = vert2->screen_y - vert1->screen_y;
        const float cross = dx1 * dy2 - dy1 * dx2;

        /* Zero area: nothing to draw on the N64, but the PVR can rasterise it as a short line.
           MM hides actors by scaling them to 0 and still draws them: after the Great Fairy
           reunion she stays at scale 0, her double-sided hair and dress (no culling) all on
           one point, and real hardware drew a black line where she vanished. */
        if (cross == 0.0f) {
#ifdef DC_ZERO_TRACE /* test: count the zero-area triangles dropped here, and which list sent them */
            {
                extern u32 gDcZeroTris, gDcZeroDl;
                gDcZeroTris++;
                gDcZeroDl = sDlCur ? (u32)sDlCur->dl : 0;
            }
#endif
            TRICULL(back);
            PROF_END(sPF_Tri);
            return;
        }
        if (sGeometryMode & (G_CULL_FRONT | G_CULL_BACK)) {
            if ((sGeometryMode & G_CULL_BACK) && cross <= 0.0f) {
                TRICULL(back);
                PROF_END(sPF_Tri);
                return;
            }
            if ((sGeometryMode & G_CULL_FRONT) && cross >= 0.0f) {
                TRICULL(back);
                PROF_END(sPF_Tri);
                return;
            }
        }

        DBG_TRICOUNT(sDbgFastEmit++);
        TRICULL(drawn);
#ifdef DC_PROFILE
        if (sProfInRoom && !sPtBuffering && !sTrBuffering) gDcProfRoomDirect++;
#endif
#if WALK_STATS /* the boot-trace perf report's list split */
        if (sPtBuffering) sDbgPolyPT++;
        else if (sTrBuffering) sDbgPolyTR++;
        else if (sPvrCurrentList == PVR_LIST_OP_POLY) sDbgPolyOP++;
        else if (sPvrCurrentList == PVR_LIST_TR_POLY) sDbgPolyTR++;
        else sDbgPolyPT++;
#endif
        emit_triangle_n64(vert0, vert1, vert2, 0);
    } else {
        DBG_TRICOUNT(sDbgClipEmit++);
        TRICULL(clipped);
        PROF_CAND_WHY(WHY_CLIP);
#ifdef DC_PROFILE
        if (sProfInRoom) gDcProfRoomClip++;
#endif
#if WALK_STATS /* the boot-trace perf report's list split */
        if (sPtBuffering) sDbgPolyPT++;
        else if (sTrBuffering) sDbgPolyTR++;
        else if (sPvrCurrentList == PVR_LIST_OP_POLY) sDbgPolyOP++;
        else if (sPvrCurrentList == PVR_LIST_TR_POLY) sDbgPolyTR++;
        else sDbgPolyPT++;
#endif
        int numOut = clip_polygon(v0, v1, v2);
        if (numOut < 3) {
            PROF_END(sPF_Tri);
            return;
        }

        /* Backface cull in screen space (same test as the fast path; fan tris
           share winding, so cull once on the first). */
        if (sGeometryMode & (G_CULL_FRONT | G_CULL_BACK)) {
            float dx1 = sClipOutv[0]->screen_x - sClipOutv[1]->screen_x;
            float dy1 = sClipOutv[0]->screen_y - sClipOutv[1]->screen_y;
            float dx2 = sClipOutv[2]->screen_x - sClipOutv[1]->screen_x;
            float dy2 = sClipOutv[2]->screen_y - sClipOutv[1]->screen_y;
            float cross = dx1 * dy2 - dy1 * dx2;
            if ((sGeometryMode & G_CULL_BACK) && cross <= 0.0f) { PROF_END(sPF_Tri); return; }
            if ((sGeometryMode & G_CULL_FRONT) && cross >= 0.0f) { PROF_END(sPF_Tri); return; }
        }

        for (int i = 1; i < numOut - 1; i++)
            emit_triangle_n64(sClipOutv[0], sClipOutv[i], sClipOutv[i + 1], 0);
    }
    PROF_END(sPF_Tri);
}


#ifdef DC_CC_TRACE
/* Trace: print each distinct combine mode the first time it is set, decoded. */
static void cc_trace(u32 w0, u32 w1) {
    static const char* const sA[16] = { "COMB", "TEX0", "TEX1", "PRIM", "SHADE", "ENV", "1", "NOISE",
                                        "0", "0", "0", "0", "0", "0", "0", "0" };
    static const char* const sB[16] = { "COMB", "TEX0", "TEX1", "PRIM", "SHADE", "ENV", "CENTER", "K4",
                                        "0", "0", "0", "0", "0", "0", "0", "0" };
    static const char* const sC[32] = { "COMB", "TEX0", "TEX1", "PRIM", "SHADE", "ENV", "SCALE", "COMB_A",
                                        "TEX0_A", "TEX1_A", "PRIM_A", "SHADE_A", "ENV_A", "LOD", "PRIM_LOD", "K5",
                                        "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0" };
    static const char* const sD[8] = { "COMB", "TEX0", "TEX1", "PRIM", "SHADE", "ENV", "1", "0" };
    static const char* const sAa[8] = { "COMB", "TEX0", "TEX1", "PRIM", "SHADE", "ENV", "1", "0" };
    static const char* const sAc[8] = { "LOD", "TEX0", "TEX1", "PRIM", "SHADE", "ENV", "PRIM_LOD", "0" };
    static u32 sSeen[512][2];
    static int sSeenN;

    for (int i = 0; i < sSeenN; i++) {
        if (sSeen[i][0] == w0 && sSeen[i][1] == w1) return;
    }
    if (sSeenN < 512) {
        sSeen[sSeenN][0] = w0;
        sSeen[sSeenN][1] = w1;
        sSeenN++;
    }
    printf("CC f%u %s c0 (%s-%s)*%s+%s a0 (%s-%s)*%s+%s | c1 (%s-%s)*%s+%s a1 (%s-%s)*%s+%s | t0 fmt%u siz%u t1 fmt%u "
           "siz%u geo %08X dl %08X\n",
           (unsigned)sDbgFrameNo, ((sOtherModeH >> 20) & 3) == 1 ? "2CYC" : "1CYC", sA[(w0 >> 20) & 0xF],
           sB[(w1 >> 28) & 0xF], sC[(w0 >> 15) & 0x1F], sD[(w1 >> 15) & 0x7], sAa[(w0 >> 12) & 0x7],
           sAa[(w1 >> 12) & 0x7], sAc[(w0 >> 9) & 0x7], sAa[(w1 >> 9) & 0x7], sA[(w0 >> 5) & 0xF],
           sB[(w1 >> 24) & 0xF], sC[w0 & 0x1F], sD[(w1 >> 6) & 0x7], sAa[(w1 >> 21) & 0x7], sAa[(w1 >> 3) & 0x7],
           sAc[(w1 >> 18) & 0x7], sAa[w1 & 0x7], (unsigned)sTiles[0].fmt, (unsigned)sTiles[0].siz,
           (unsigned)sTiles[1].fmt, (unsigned)sTiles[1].siz, (unsigned)sGeometryMode, (unsigned)sDbgLastDl);
}
#endif

static int cc_zero_c(int m) { return m >= 16 || m == 7; } /* 5-bit c mux selecting 0 (we map 7 to 0 too) */

/* Recolour key for the current combiner and prim/env colours (0 = not a recolour combiner). */
static u32 recolor_key_now(void) {
    const __typeof__(sCombinerState)* c = &sCombinerState;
    int a, b, mode = 0;

    int same = (c->a1 == c->a0 && c->b1 == c->b0 && c->c1 == c->c0 && c->d1 == c->d0);
    /* cycle 1 colour is COMBINED, or COMBINED times a non-texture input */
    int c1pass = (c->d1 == 0 && cc_zero_c(c->c1));
    int c1mul = (c->b1 >= 8 && c->d1 == 7 &&
                 ((c->a1 == 0 && c->c1 != 0 && c->c1 != 1 && c->c1 != 2 && c->c1 != 7 && c->c1 != 8 &&
                   c->c1 != 9 && c->c1 < 16) ||
                  (c->c1 == 0 && c->a1 >= 3 && c->a1 <= 6)));
    int tex0c = (c->a0 == 1 || c->a0 == 2 || c->b0 == 1 || c->b0 == 2 || c->c0 == 1 || c->c0 == 2 || c->c0 == 8 ||
                 c->c0 == 9 || c->d0 == 1 || c->d0 == 2);
    int tex1c = (c->a1 == 1 || c->a1 == 2 || c->b1 == 1 || c->b1 == 2 || c->c1 == 1 || c->c1 == 2 || c->c1 == 8 ||
                 c->c1 == 9 || c->d1 == 1 || c->d1 == 2);
    int texa = (c->aa0 == 1 || c->aa0 == 2 || c->ab0 == 1 || c->ab0 == 2 || c->ac0 == 1 || c->ac0 == 2 ||
                c->ad0 == 1 || c->ad0 == 2 || c->aa1 == 1 || c->aa1 == 2 || c->ab1 == 1 || c->ab1 == 2 ||
                c->ac1 == 1 || c->ac1 == 2 || c->ad1 == 1 || c->ad1 == 2);

    sRecolorModeNow = 0;
    /* R1: cycle 0 is (A - B) * TEX0 + B; cycle 1 repeats it, passes COMBINED through or
       multiplies it by a non-texture input (the get-item models: ... | COMBINED * SHADE) */
    if ((c->a0 == 3 || c->a0 == 5) && (c->b0 == 3 || c->b0 == 5) && c->a0 != c->b0 && c->c0 == 1 && c->d0 == c->b0 &&
        (same || c1pass || c1mul)) {
        mode = same ? 2 : 1; /* repeated: the whole result is the lerp */
        a = c->a0;
        b = c->b0;
    /* R2: cycle 1 is (A - B) * COMBINED + B and cycle 0 is mostly TEX0 (TEX0 plus a detail term) */
    } else if ((c->a1 == 3 || c->a1 == 5) && (c->b1 == 3 || c->b1 == 5) && c->a1 != c->b1 && c->c1 == 0 &&
               c->d1 == c->b1 && (c->d0 == 1 || (c->a0 == 1 && cc_zero_c(c->c0) == 0 && c->d0 == 7))) {
        mode = 2;
        a = c->a1;
        b = c->b1;
    /* W: the colour never reads a texel but the alpha does (glows, most particle effects):
       the PVR would still multiply the colour by the texel, darkening I/IA edges */
    } else if (!tex0c && !tex1c && texa) {
        mode = 3;
        a = b = 6;
    }
    if (mode == 0) return 0;
    /* Bake only when needed: with B = ENV and A >= B in every channel, the offset-colour
       path (vertex (A - B), texture, + ENV) is exact for the plain forms; re-baking there
       only churned (message text re-baked every glyph each frame as its colours faded). */
    /* ... and when a channel goes only slightly negative the clamp costs little, while
       the colours may drift every frame (Clock Town's sky tiles follow the time of day):
       baking needs a deficit of more than ~10% somewhere. */
    /* Not for two-texture draws: their second pass gets no offset colour, so the skipped
       path drew TEXEL1 times (A - B) alone (Tatl's glow showed a blue crescent). */
    if (b == 5 && !sMultiTexEnabled && (mode == 2 || (mode == 1 && c1pass))) {
        const float* A = (a == 3) ? sPrimColor : sEnvColor;

        if (A[0] >= sEnvColor[0] - 0.1f && A[1] >= sEnvColor[1] - 0.1f && A[2] >= sEnvColor[2] - 0.1f) return 0;
    }
    sRecolorModeNow = mode;
    {
        static const float sWhite[4] = { 1, 1, 1, 1 };
        const float* A = (a == 3) ? sPrimColor : (a == 5) ? sEnvColor : sWhite;
        const float* B = (b == 3) ? sPrimColor : (b == 5) ? sEnvColor : sWhite;
        u32 h = 0x811C9DC5u ^ (u32)mode;

        /* Rounded to 6 bits per channel: colours that drift every frame (Clock Town's
           backdrop follows the time of day) then re-bake only every few levels. 4 bits (the
           old ARGB4444 output precision) moved the night sky's env colour by up to 8 levels
           per channel, a purple cast once opaque bakes went to RGB565. */
        for (int i = 0; i < 3; i++) {
            u32 qa = (u32)(A[i] * 63.0f + 0.5f), qb = (u32)(B[i] * 63.0f + 0.5f);

            sRecolorA[i] = (float)qa * (1.0f / 63.0f);
            sRecolorB[i] = (float)qb * (1.0f / 63.0f);
            h = (h ^ qa) * 16777619u;
            h = (h ^ qb) * 16777619u;
        }
        return h | 1u;
    }
}

/* After a combiner or prim/env change: a new recolour key needs a new texture and batch. */
static void recolor_update(void) {
    u32 k = recolor_key_now();

    if (k != sTexRecolor || sRecolorModeNow != sRecolorMode) {
        flush_triangles();
        sTexRecolor = k;
        sRecolorMode = sRecolorModeNow;
        sTiles[1].texDirty = 1; /* a two-texture draw recolours tile 1 too */
        sTiles[G_TX_RENDERTILE].texDirty = 1;
        sPvrColDirty = 1;
        sPvrTexDirty = 1;
    }
}


static void handle_setcombine(u32 w0, u32 w1) {
#ifdef DC_CC_TRACE
    cc_trace(w0, w1);
#endif
#ifndef DC_NO_REDUN_SKIP
    /* The mode already in force (~40% in Clock Town): the parse, the recolour and product
       choices and the combiner caches only depend on the mode (and colours, whose own
       commands keep them current); the alpha-test and buffering choice below also reads
       the other modes and the current list, so it still runs. */
    if (sCombineMode == (((u64)w0 << 32) | w1) && sCombineValid && !DC_REDUN_NO_CC) {
        sCombSame = 1;
    } else
#endif
    {
        sCombSame = 0;
        sCombineValid = 1;
        sEmitCacheDirty = 1;
        sCombCacheDirty = 1;
        sCcVer++;
        sCombineMode = ((u64)w0 << 32) | w1;
        parse_combiner();
        recolor_update();
        product_update();
    }
    u32 ac_cc = sOtherModeL & 0x3;
    int cvg_cc = (sOtherModeL >> 12) & 0x1;
    int newAt = (ac_cc == 1) || (cvg_cc && sCombinerState.alpha_uses_texture);
    if (newAt != sAlphaTestEnabled) {
        sPvrTexDirty = 1;
        sPvrColDirty = 1;
        sAlphaTestEnabled = newAt;
    }
    if (sBlendingEnabled) {
        /* Blended geometry inside OPA can't blend on the PVR OP list, so defer it
           to the TR buffer (flushed at the OPA->XLU boundary). Past the boundary
           we're already on TR -> render live. */
        sPtBuffering = 0;
        if (sPvrCurrentList == PVR_LIST_OP_POLY) {
            if (!sTrBuffering) {
                flush_triangles();
                sTrBuffering = 1;
                sPvrNeedHeader = 1;
            }
        } else if (sTrBuffering) {
            sTrBuffering = 0;
            sPvrNeedHeader = 1;
        }
    } else if (sAlphaTestEnabled) {
        /* Alpha-test-only: buffer for PT list instead of switching to TR */
        if (sTrBuffering) { sTrBuffering = 0; sPvrNeedHeader = 1; }
        if (!sPtBuffering) {
            flush_triangles();
            sPtBuffering = 1;
            sPvrNeedHeader = 1;
        }
    } else {
        sPtBuffering = 0;
        if (sTrBuffering) { sTrBuffering = 0; sPvrNeedHeader = 1; }
    }
    if (sLensBracket) {
        /* Lens bracket: everything rides the deferred TR buffer as modifier-affected */
        sPtBuffering = 0;
        if (!sTrBuffering) { flush_triangles(); sTrBuffering = 1; sPvrNeedHeader = 1; }
    }
}

static void handle_othermode_apply_alpha(void) {
    u32 ac = sOtherModeL & 0x3;
    int cvg_x_alpha = (sOtherModeL >> 12) & 0x1;
    int newAlphaTest = (ac == 1) || (cvg_x_alpha && sCombinerState.alpha_uses_texture);
    if (newAlphaTest != sAlphaTestEnabled) {
        sPvrTexDirty = 1;
        sPvrColDirty = 1;
    }
    sAlphaTestEnabled = newAlphaTest;
    if (sBlendingEnabled) {
        /* Blended geometry inside OPA can't blend on the PVR OP list, so defer it
           to the TR buffer (flushed at the OPA->XLU boundary). Past the boundary
           we're already on TR -> render live. */
        sPtBuffering = 0;
        if (sPvrCurrentList == PVR_LIST_OP_POLY) {
            if (!sTrBuffering) {
                flush_triangles();
                sTrBuffering = 1;
                sPvrNeedHeader = 1;
            }
        } else if (sTrBuffering) {
            sTrBuffering = 0;
            sPvrNeedHeader = 1;
        }
    } else if (sAlphaTestEnabled) {
        if (sTrBuffering) { sTrBuffering = 0; sPvrNeedHeader = 1; }
        if (!sPtBuffering) {
            flush_triangles();
            sPtBuffering = 1;
            sPvrNeedHeader = 1;
        }
    } else {
        sPtBuffering = 0;
        if (sTrBuffering) { sTrBuffering = 0; sPvrNeedHeader = 1; }
    }
    if (sLensBracket) {
        /* Lens bracket: everything rides the deferred TR buffer as modifier-affected */
        sPtBuffering = 0;
        if (!sTrBuffering) { flush_triangles(); sTrBuffering = 1; sPvrNeedHeader = 1; }
    }
}

/* FORCE_BL with a blender formula whose result does not depend on alpha writes the
   incoming colour as is: (P*A + M*B) with A = 0, B = 1, M = IN, or P = M = IN with
   B = 1-A. Look at the cycle that produces the output (the second in 2-cycle mode). Zora
   Cape's near-shore water layer (0x0F0A4000: IN*0 + IN*1, no z) is one: it hides the
   shallow seabed on the N64, but was alpha-blended here with its alpha of 0. */
static int blender_passes_input(u32 oml, u32 omh) {
    int two = ((omh >> G_MDSFT_CYCLETYPE) & 3) == (G_CYC_2CYCLE >> G_MDSFT_CYCLETYPE);
    u32 p = two ? (oml >> 28) & 3 : (oml >> 30) & 3;
    u32 a = two ? (oml >> 24) & 3 : (oml >> 26) & 3;
    u32 m = two ? (oml >> 20) & 3 : (oml >> 22) & 3;
    u32 b = two ? (oml >> 16) & 3 : (oml >> 18) & 3;

    if (a == 3 /* 0 */ && b == 2 /* 1 */ && m == 0 /* IN */) return 1;
    if (p == 0 && m == 0 && a == 0 /* A_IN */ && b == 0 /* 1-A */) return 1;
    return 0;
}

static int othermode_blends(u32 oml, u32 omh) {
    u32 zmode = (oml >> 10) & 0x3;
    int force_bl = (oml >> 14) & 0x1;

    if (zmode == 2 || zmode == 3) return 1;
    return force_bl && !blender_passes_input(oml, omh);
}

/* Render-mode state from sOtherModeL (and the cycle type in sOtherModeH, which decides
   which blender cycle is the output one). */
static void othermode_l_apply(void) {
    u32 zmode = (sOtherModeL >> 10) & 0x3;
    int newBlend = othermode_blends(sOtherModeL, sOtherModeH);
    int new_fog_mode = ((sOtherModeL >> 30) == G_BL_CLR_FOG) || ((sOtherModeL >> 30) == G_BL_A_FOG);

    if (new_fog_mode != sFogMode || newBlend != sBlendingEnabled) {
        sPvrTexDirty = 1;
        sPvrColDirty = 1;
    }

    sFogMode = new_fog_mode;
    sBlendingEnabled = newBlend;
    apply_depth_settings();
    flush_triangles();
    sPolygonOffsetBias = (zmode == 3) ? 0.01f : 0.0f;
    handle_othermode_apply_alpha();
    sOmlApplied = 1;
    sOmlAppliedL = sOtherModeL;
    sOmlAppliedH = sOtherModeH;
}

/* F3DEX2 G_SETOTHERMODE_L/H: w0 bits 8-15 hold 32 - shift - len and bits 0-7 hold len - 1
   (gbi.h gSPSetOtherMode). Both were read as the raw shift and length, so partial updates hit
   the wrong bits: gDPSetCycleType rewrote bit 10 and never set the cycle type, and
   gDPSetRenderMode left the blender's top four bits stale and cleared the alpha compare. */
static u32 othermode_mask(u32 w0) {
    const u32 len = (w0 & 0xFF) + 1;
    const u32 shift = 32 - ((w0 >> 8) & 0xFF) - len;

    if (len >= 32) return 0xFFFFFFFFu;
    return ((1u << len) - 1) << (shift & 31);
}

static void handle_setothermode_l(u32 w0, u32 w1) {
    u32 mask = othermode_mask(w0);
    const u32 prev = sOtherModeL;
    sOtherModeL = (sOtherModeL & ~mask) | (w1 & mask);
#ifndef DC_NO_REDUN_SKIP
    /* The value already in force (~150 of ~170 a frame in Clock Town): everything derived from
       it is unchanged, so no new header; the alpha-test/buffering choice also reads the
       combiner and the current list, so it still runs. */
    if (sOmlApplied && sOtherModeL == sOmlAppliedL && sOtherModeH == sOmlAppliedH && !DC_REDUN_NO_OML) {
        handle_othermode_apply_alpha();
        return;
    }
#else
    (void)prev;
#endif
    othermode_l_apply();
}

static void handle_setothermode_h(u32 w0, u32 w1) {
    u32 mask = othermode_mask(w0);
    u32 prev = sOtherModeH;
    sOtherModeH = (sOtherModeH & ~mask) | (w1 & mask);
    sTlutType = (sOtherModeH >> 14) & 0x3;
    if ((sOtherModeH ^ prev) & (0x3 << 12))
        sPvrTexDirty = 1;
    /* 1- vs 2-cycle picks which blender cycle produces the output: games often set the
       render mode first and the cycle type after (a 2-cycle mode's first cycle is usually a
       pass-through, which read as opaque until the switch: Tatl's glow drew as a square) */
    if ((sOtherModeH ^ prev) & (0x3 << G_MDSFT_CYCLETYPE))
        othermode_l_apply();
}

static void handle_rdpsetothermode(u32 w0, u32 w1) {
    u32 prevH = sOtherModeH;
    sOtherModeH = w0 & 0x00FFFFFF;
    sOtherModeL = w1;
    sTlutType = (sOtherModeH >> 14) & 0x3;
    if ((sOtherModeH ^ prevH) & (0x3 << 12))
        sPvrTexDirty = 1;
    u32 zmode = (sOtherModeL >> 10) & 0x3;
    int newBlend = othermode_blends(sOtherModeL, sOtherModeH);
    int new_fog_mode = ((sOtherModeL >> 30) == G_BL_CLR_FOG) || ((sOtherModeL >> 30) == G_BL_A_FOG);

    if (new_fog_mode != sFogMode || newBlend != sBlendingEnabled) {
        sPvrTexDirty = 1;
        sPvrColDirty = 1;
    }
    
    sBlendingEnabled = newBlend;
    apply_depth_settings();
    flush_triangles();
    sPolygonOffsetBias = (zmode == 3) ? 0.01f : 0.0f;
    handle_othermode_apply_alpha();
    sOmlApplied = 0; /* derived state set here differs from othermode_l_apply's (fog mode) */
}

static void handle_settile(u32 w0, u32 w1) {
    if (sProdWanted) prod_tiles_changed();
    sEmitCacheDirty = 1;
    int tile = (w1 >> 24) & 0x7;
    sTiles[tile].fmt = (w0 >> 21) & 0x7;
    sTiles[tile].siz = (w0 >> 19) & 0x3;
    sTiles[tile].line = (w0 >> 9) & 0x1FF;
    sTiles[tile].tmem = w0 & 0x1FF;
    sTiles[tile].palette = (w1 >> 20) & 0xF;
    sTiles[tile].cmt = (w1 >> 18) & 0x3;
    sTiles[tile].maskt = (w1 >> 14) & 0xF;
    sTiles[tile].shiftt = (w1 >> 10) & 0xF;
    sTiles[tile].cms = (w1 >> 8) & 0x3;
    sTiles[tile].masks = (w1 >> 4) & 0xF;
    sTiles[tile].shifts = w1 & 0xF;
    // N64 hardware: mask=0 means clamp regardless of cms/cmt.
    // 2^0 = 1 texel repeat region, so the HW effectively clamps.
    if (sTiles[tile].masks == 0)
        sTiles[tile].cms = G_TX_CLAMP;
    if (sTiles[tile].maskt == 0)
        sTiles[tile].cmt = G_TX_CLAMP;
    {
        u32 old_cmt = sTiles[0].texCmt;
        u32 old_cms = sTiles[0].texCms;
        if (tile == 0 && (sTiles[0].cmt != old_cmt || sTiles[0].cms != old_cms))
            sPvrTexDirty = 1;
    }
    if (tile != 7 && sTmemLoad[sTiles[tile].tmem & 0x1FF].valid) {
        const TmemLoad* m = &sTmemLoad[sTiles[tile].tmem & 0x1FF];

        sTiles[tile].texAddr = m->texAddr;
        sTiles[tile].src_stride = m->src_stride;
        sTileLoad[tile] = m->load;
    } else if (tile != 7 && sTiles[7].tmem == sTiles[tile].tmem && sTiles[7].texAddr != 0) {
        sTiles[tile].texAddr = sTiles[7].texAddr;
        sTiles[tile].src_stride = sTiles[7].src_stride;
        sTileLoad[tile] = sTileLoad[7];
    } else if (sTiles[tile].texAddr == 0) {
        for (int j = 0; j < 8; j++) {
            if (j != tile && sTiles[j].tmem == sTiles[tile].tmem && sTiles[j].texAddr != 0) {
                sTiles[tile].texAddr = sTiles[j].texAddr;
                sTiles[tile].src_stride = sTiles[j].src_stride;
                sTileLoad[tile] = sTileLoad[j];
                break;
            }
        }
    }
}

/* The raw palette equals the saved copy of the last one loaded (count entries). Most loads
   repeat it: 32 bytes per step with one test, the source prefetched a line ahead. */
static int tlut_same(const u16* raw, int count) {
    const int bytes = count * 2;
    if (((uintptr_t)raw & 3) != 0) return memcmp(raw, sLastTlutRaw, bytes) == 0;
    const u32* a = (const u32*)raw;
    const u32* b = (const u32*)sLastTlutRaw;
    int n = bytes >> 5;
    while (n-- > 0) {
        __builtin_prefetch(a + 8);
        const u32 d = (a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3]) | (a[4] ^ b[4]) | (a[5] ^ b[5]) |
                      (a[6] ^ b[6]) | (a[7] ^ b[7]);
        if (d) return 0;
        a += 8;
        b += 8;
    }
    return memcmp(a, b, bytes & 31) == 0;
}

static void handle_loadtlut(u32 w0, u32 w1) {
    int tile = (w1 >> 24) & 0x7;
    int count = ((w1 >> 14) & 0x3FF) + 1;
    void* palData = pc_resolve_addr(sCurTexAddr);
    int offset = sTiles[tile].tmem - 256;
    if (offset < 0) offset = 0;

    if (palData && (offset + count) <= 256) {
        /* Palette dedup: skip the convert/checksum/re-resolve block when this load is
           byte-identical to the previous one (same raw bytes, dest region and TLUT type).
           Compared against a saved copy of the raw palette (palettes are mutated in
           place, so pointers can't be trusted); stops at the first difference, where the
           old FNV hash multiplied through every entry. */
        const u16* raw = (const u16*)palData;
        sTlutCalls++;
        if (offset == sLastTlutOffset && count == sLastTlutCount && (int)sTlutType == sLastTlutType &&
            tlut_same(raw, count)) {
            sTlutRedundant++;
            return;
        }
        memcpy(sLastTlutRaw, raw, count * 2);
        sLastTlutOffset = offset;
        sLastTlutCount = count;
        sLastTlutType = (int)sTlutType;
        {
            /* Assets are u64 words in little-endian order, so the big-endian entry i of each
               4-entry group is the native u16 at index i ^ 3 (what swap_bytes_64 + bswap16
               produced; a trailing partial group was never swapped). sTlutSum tracks the
               sum of sTLUT for compute_tlut_checksum(). */
            const int full = count & ~3;
            u16* const dst = &sTLUT[offset]; /* TMEM destination (MM loads CI4 palettes at e.g. entry 240) */
            u32 sum = sTlutSum;
            /* the type test and the group/tail choice hoisted out of the per-entry loop */
            if (sTlutType == 3) {
                for (int j = 0; j < full; j++) {
                    const u16 v = ia16_to_rgba16(raw[j ^ 3]);
                    sum += (u32)v - (u32)dst[j];
                    dst[j] = v;
                }
            } else {
                for (int j = 0; j < full; j++) {
                    const u16 r = raw[j ^ 3];
                    const u16 v = (u16)((r << 15) | (r >> 1));
                    sum += (u32)v - (u32)dst[j];
                    dst[j] = v;
                }
            }
            for (int j = full; j < count; j++) {
                u16 v = __builtin_bswap16(raw[j]);
                v = (sTlutType == 3) ? ia16_to_rgba16(v) : (u16)((v << 15) | (v >> 1));
                sum += (u32)v - (u32)dst[j];
                dst[j] = v;
            }
            sTlutSum = sum;
        }
        sTlutDirty = 1;

        if (sTiles[G_TX_RENDERTILE].fmt == G_IM_FMT_CI &&
            sTiles[G_TX_RENDERTILE].texAddr != 0 &&
            sTiles[G_TX_RENDERTILE].width > 0 &&
            sTiles[G_TX_RENDERTILE].height > 0) {
            sTlutChecksum = compute_tlut_checksum();
            sTlutDirty = 0;
            flush_triangles();
            sTiles[G_TX_RENDERTILE].texDirty = 0;
            TextureCacheEntry* tex = get_texture(
                sTiles[G_TX_RENDERTILE].texAddr,
                sTiles[G_TX_RENDERTILE].fmt,
                sTiles[G_TX_RENDERTILE].siz,
                sTiles[G_TX_RENDERTILE].width,
                sTiles[G_TX_RENDERTILE].height,
                sTiles[G_TX_RENDERTILE].line,
                sTiles[G_TX_RENDERTILE].texCms,
                sTiles[G_TX_RENDERTILE].texCmt,
                sTiles[G_TX_RENDERTILE].palette,
                sTiles[G_TX_RENDERTILE].src_stride);
            if (tex != NULL) {
                sTiles[G_TX_RENDERTILE].texture = tex;
                sCurrentboundTexture = tex;
                get_texture_uv_scale(tex, &sCurrentTexUScale, &sCurrentTexVScale);
            }
        }
    }
}

static void handle_loadtile(u32 w0, u32 w1) {
    if (sProdWanted) prod_tiles_changed();
    sEmitCacheDirty = 1;
    int tile = (w1 >> 24) & 0x7;
    u32 uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF;
    u32 lrs = (w1 >> 12) & 0xFFF, lrt = w1 & 0xFFF;
    int uls_int = uls >> 2;
    int ult_int = ult >> 2;
    int w = ((lrs - uls) >> 2) + 1;
    int h = ((lrt - ult) >> 2) + 1;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 2048) w = 2048;
    if (h > 2048) h = 2048;

    u32 src_stride = sCurTexWidth;
    u32 bytes_per_pixel = 1;
    if (sTiles[tile].siz == G_IM_SIZ_16b) bytes_per_pixel = 2;
    else if (sTiles[tile].siz == G_IM_SIZ_32b) bytes_per_pixel = 4;
    else if (sTiles[tile].siz == G_IM_SIZ_4b) bytes_per_pixel = 0;

    u32 tile_offset;
    if (sTiles[tile].siz == G_IM_SIZ_4b)
        tile_offset = (ult_int * src_stride + uls_int) / 2;
    else
        tile_offset = (ult_int * src_stride + uls_int) * bytes_per_pixel;

    u32 tile_addr = sCurTexAddr + tile_offset;

    sTiles[tile].width = w;
    sTiles[tile].height = h;
    sTiles[tile].uls = uls;
    sTiles[tile].ult = ult;
    sTiles[tile].lrs = lrs;
    sTiles[tile].lrt = lrt;
    sTiles[tile].texAddr = tile_addr;
    sTiles[tile].src_stride = src_stride;
    sTiles[tile].texCms = sTiles[tile].cms;
    sTiles[tile].texCmt = sTiles[tile].cmt;
    sTiles[tile].texDirty = 1;
    sTileLoad[tile].w = w;
    sTileLoad[tile].h = h;
    sTileLoad[tile].stride = src_stride;
    sTileLoad[tile].texels = (u32)(w * h);
    tmem_record_load(tile);

    if (tile == 7 && sTiles[7].tmem == sTiles[0].tmem &&
        (sTiles[0].texAddr == 0 ||
         (u32)(w * h) >= (u32)(sTiles[0].width * sTiles[0].height))) {
        sTiles[0].texAddr = tile_addr;
        sTiles[0].src_stride = src_stride;
        sTiles[0].width = w;
        sTiles[0].height = h;
        sTiles[0].uls = uls;
        sTiles[0].ult = ult;
        sTiles[0].texCms = sTiles[tile].texCms;
        sTiles[0].texCmt = sTiles[tile].texCmt;
        sTiles[0].texDirty = 1;
        sTileLoad[0] = sTileLoad[tile];
        sCurrentUls = uls / 4.0f - 0.5f;
        sCurrentUlt = -0.5f;
        flush_triangles();
    }
}

static void handle_settilesize(u32 w0, u32 w1) {
    if (sProdWanted) prod_tiles_changed();
    sEmitCacheDirty = 1;
    int tile = (w1 >> 24) & 0x7;
    u32 uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF;
    u32 lrs = (w1 >> 12) & 0xFFF, lrt = w1 & 0xFFF;
    int w = (((int)lrs - (int)uls) >> 2) + 1;
    int h = (((int)lrt - (int)ult) >> 2) + 1;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 2048) w = 2048;
    if (h > 2048) h = 2048;

    int tex_w = w, tex_h = h;
    u32 eff_cms = sTiles[tile].cms;
    u32 eff_cmt = sTiles[tile].cmt;
    if (sTiles[tile].masks == 0)
        eff_cms = G_TX_CLAMP;
    if (sTiles[tile].maskt == 0)
        eff_cmt = G_TX_CLAMP;

    /* Loaded extent (see sTileLoad). LoadTile recorded its rect; for LoadBlock the
       row width comes from this tile's `line` and the height from the texel count. */
    int load_w = sTileLoad[tile].w, load_h = sTileLoad[tile].h;
    u32 load_stride = sTileLoad[tile].stride;
    if (load_w <= 0 && sTileLoad[tile].texels > 0 && sTiles[tile].line > 0) {
        load_w = tile_line_texels(sTiles[tile].line, sTiles[tile].siz);
        /* (a shift for the usual power-of-two widths: the division routine's table misses
           the console's data cache, and this runs for most texture loads) */
        load_h = (load_w <= 0) ? 0
                 : ((load_w & (load_w - 1)) == 0) ? (int)(sTileLoad[tile].texels >> __builtin_ctz((u32)load_w))
                                                  : (int)(sTileLoad[tile].texels / (u32)load_w);
        load_stride = 0;
    }
    u32 src_stride = sTiles[tile].src_stride;

    if (sTiles[tile].masks > 0) {
        int mask_w = 1 << sTiles[tile].masks;
        if (mask_w < tex_w) {
            tex_w = mask_w;                 /* window wider than the period: repeat */
            eff_cms &= ~G_TX_CLAMP;
        } else if (mask_w > tex_w && !(eff_cms & G_TX_CLAMP)) {
            /* Window NARROWER than the wrap period: the RDP still wraps at the
               mask across the whole loaded row (Triforce 32-wide window, 64 mask).
               Decode the full period, bounded by what was actually loaded. */
            tex_w = (load_w > 0 && load_w < mask_w) ? load_w : mask_w;
        }
    }
    if (sTiles[tile].maskt > 0) {
        int mask_h = 1 << sTiles[tile].maskt;
        if (mask_h < tex_h) {
            tex_h = mask_h;
            eff_cmt &= ~G_TX_CLAMP;
        } else if (mask_h > tex_h && !(eff_cmt & G_TX_CLAMP)) {
            tex_h = (load_h > 0 && load_h < mask_h) ? load_h : mask_h;
        }
    }
    /* Rows narrower than the loaded rows (a 32-texel period over 64-texel rows)
       must be pulled out at the loaded stride, not read contiguously. */
    if (load_w > 0 && tex_w < load_w)
        src_stride = load_stride ? load_stride : (u32)load_w;

    sTiles[tile].src_stride = src_stride;
    sTiles[tile].width = tex_w;
    sTiles[tile].height = tex_h;
    sTiles[tile].uls = uls;
    sTiles[tile].ult = ult;
    sTiles[tile].lrs = lrs;
    sTiles[tile].lrt = lrt;
    sTiles[tile].texCms = eff_cms;
    sTiles[tile].texCmt = eff_cmt;
    sTiles[tile].texDirty = 1;
    if (tile == G_TX_RENDERTILE) {
        sCurrentTexWidth = tex_w;
        sCurrentTexHeight = tex_h;
        sCurrentUls = uls / 4.0f - 0.5f;
        sCurrentUlt = ult / 4.0f - 0.5f;
        flush_triangles();
    }
}

static void handle_loadblock(u32 w0, u32 w1) {
    if (sProdWanted) prod_tiles_changed();
    int tile = (w1 >> 24) & 0x7;
    u32 texels = ((w1 >> 12) & 0xFFF) + 1;

    sTiles[tile].texAddr = sCurTexAddr;
    sTiles[tile].fmt = sCurTexFmt;
    sTiles[tile].siz = sCurTexSiz;
    sTiles[tile].width = sCurTexWidth;
    sTiles[tile].src_stride = 0;
    sTiles[tile].texCms = sTiles[tile].cms;
    sTiles[tile].texCmt = sTiles[tile].cmt;
    sTiles[tile].texDirty = 1;
    sTileLoad[tile].w = 0;          /* row width unknown until SetTileSize sees `line` */
    sTileLoad[tile].h = 0;
    sTileLoad[tile].stride = 0;
    sTileLoad[tile].texels = texels;
    tmem_record_load(tile);

    if (sCurTexWidth > 0) {
        sTiles[tile].height = ((sCurTexWidth & (sCurTexWidth - 1)) == 0) ? texels >> __builtin_ctz((u32)sCurTexWidth)
                                                                       : texels / sCurTexWidth;
        if (sTiles[tile].height < 1) sTiles[tile].height = 1;
    } else {
        sTiles[tile].height = 1;
    }

    /* A load into the TMEM slot tile 0 points at means tile 0 now samples THIS
       data -- but through tile 0's OWN format, size, dims and clamp modes, which
       are set by its own SetTile/SetTileSize, not by the load tile. Only the data
       pointer (and load extent) moves. Copying fmt/siz/dims from the load tile
       (siz = G_IM_SIZ_16b LOAD_BLOCK, SetTextureImage width = 1) was harmless in
       the plain gsDPLoadTextureBlock flow, where SetTile(0)/SetTileSize(0) follow
       and overwrite them, but a gsDPLoadMultiBlock into tmem 0x0000 for tile 1 is
       followed by nothing for tile 0: it was left as a 1 x N "16-bit" texture and
       decoded as garbage. Every such DL in the game was broken on HW 2026-09-08:
       the goddess aura, the Triforce, the light ring (creation cutscene), the
       time warp and the crystal light. */
    if (tile == 7 && sTiles[7].tmem == sTiles[0].tmem) {
        sTiles[0].texAddr = sCurTexAddr;
        sTiles[0].src_stride = 0;
        sTiles[0].texDirty = 1;
        sTileLoad[0] = sTileLoad[tile];
    }
}

static void handle_fillrect_impl(u32 w0, u32 w1);
#ifdef DC_BOOT_TRACE
static u32 sDbg_handle_fillrect_n;
static uint64_t sDbg_handle_fillrect_ns;
#endif
static void handle_fillrect(u32 w0, u32 w1) {
#ifdef DC_BOOT_TRACE
    uint64_t _t = timer_ns_gettime64();
    handle_fillrect_impl(w0, w1);
    sDbg_handle_fillrect_n++;
    sDbg_handle_fillrect_ns += timer_ns_gettime64() - _t;
#else
    handle_fillrect_impl(w0, w1);
#endif
}
static void handle_fillrect_impl(u32 w0, u32 w1) {
    PROF_BEGIN(sPF_Draw2D);
    flush_triangles();
    u32 xl = (w1 >> 12) & 0xFFF;
    u32 yl = w1 & 0xFFF;
    u32 xh = (w0 >> 12) & 0xFFF;
    u32 yh = w0 & 0xFFF;
    float x0 = xl / 4.0f * SCREEN_SCALE;
    float y0 = yl / 4.0f * SCREEN_SCALE;
    float x1 = xh / 4.0f * SCREEN_SCALE;
    float y1 = yh / 4.0f * SCREEN_SCALE;
    
    float combined[4] ;
    // jn64 -- DOUBLECHECK
    get_combiner_color(sFillColor, combined);
    uint8_t r = (uint8_t)(combined[0] * 255.0f);
    uint8_t g = (uint8_t)(combined[1] * 255.0f);
    uint8_t b = (uint8_t)(combined[2] * 255.0f);
    uint8_t a = (uint8_t)(combined[3] * 255.0f);
    u32 cycleType = (sOtherModeH >> 20) & 0x3;
    if (cycleType == 3) { /* G_CYC_FILL - LR corner is inclusive on N64 */
        x1 += SCREEN_SCALE;
        y1 += SCREEN_SCALE;
        r = (uint8_t)(sFillColor[0] * 255.0f);
        g = (uint8_t)(sFillColor[1] * 255.0f);
        b = (uint8_t)(sFillColor[2] * 255.0f);
        a = (uint8_t)(sFillColor[3] * 255.0f);
    }
    if (sScisActive) { /* trim to the scissor (see sScisActive) */
        x0 = fmaxf(x0, (float)sPvrScisX1); y0 = fmaxf(y0, (float)sPvrScisY1);
        x1 = fminf(x1, (float)sPvrScisX2); y1 = fminf(y1, (float)sPvrScisY2);
        if (x1 <= x0 || y1 <= y0) { PROF_END(sPF_Draw2D); return; }
    }

    {
        u32 _fc = vismono_argb(((u32)a << 24) | ((u32)r << 16) | ((u32)g << 8) | b);
        r = (_fc >> 16) & 0xFF; g = (_fc >> 8) & 0xFF; b = _fc & 0xFF;
    }

#ifdef DC_BOOT_TRACE
    if ((x1 - x0) > 200.0f * SCREEN_SCALE && (y1 - y0) > 150.0f * SCREEN_SCALE && (sPC_Frames % 60) == 0) {
        printf("FILLTRACE f%u argb %02X%02X%02X%02X cyc %u list %d blend %d doAdd %d maxZ %.4f\n", (unsigned)sPC_Frames,
               a, r, g, b, (unsigned)cycleType, (int)sPvrCurrentList, (int)sBlendingEnabled, (int)sDoAdd,
               (double)sFrameMaxZ);
    }
#endif
#ifdef DC_MAGIC_TRACE
    if (x1 > 56.0f && x0 < 140.0f && y1 > 72.0f && y0 < 90.0f && (sDbgFrameNo % 60) == 0)
        printf("MAGICTRACE fill %.0f,%.0f-%.0f,%.0f f%u argb %02X%02X%02X%02X list %d blend %d\n", x0, y0, x1, y1,
               (unsigned)sDbgFrameNo, a, r, g, b, (int)sPvrCurrentList, sBlendingEnabled);
#endif
    if (sDoAdd == 3 || a > 0) {
        s2DDepth += OVERLAY_Z_STEP;
        /* Fill-cycle rects on the TR list (the letterbox bars, head of OVERLAY):
           same depth scale as every other 2D draw (texrects, ortho quads and
           no-Z-test TR polys are all s2DDepth*1e6) so paint order among 2D is
           monotonic under TR autosort: the bars sort over everything XLU drew
           before them and under the HUD drawn after. The old 1e4 left XLU-phase
           2D and no-Z effects (Zelda's Lullaby clouds) in front of the bars.
           On OP list, draw order is correct so no boost needed. */
        float z = (cycleType == 3 && sPvrCurrentList == PVR_LIST_TR_POLY) ? s2DDepth * 1e6f : s2DDepth;
        u32 fargb = ((u32)a << 24) | ((u32)r << 16) | ((u32)g << 8) | b;
        if (sPvrCurrentList == PVR_LIST_OP_POLY && a < 255 && (sBlendingEnabled || sDoAdd == 3)) {
            /* Translucent fill during the OP phase: defer to TR. Depth = just in
               front of the nearest 3D depth emitted SO FAR this frame, so the fill
               covers what was drawn before it and is covered by what comes after,
               like an RDP fill in list order. The skybox filter
               (Environment_DrawSkyboxFilters: fog-coloured, alpha from fogNear,
               drawn right after the skybox) must darken the sky only; at the 2D
               band it sat over the finished frame and darkened the world too --
               until alpha hit 255 and the opaque path took over (spin-charge
               'ground goes bright' inflection; foggy areas 950<fogNear<980
               permanently dimmed). A fade drawn after the world lands in front
               of the world. Nothing 3D yet: just above the background, like the
               no-z sky (SKY_Z_START), so everything drawn after it covers it. At the
               2D band it sat over the whole world (Igos du Ikana's throne room has
               no sky drawn first and was buried under the half-alpha fog fill). */
            float zf;
            if (sFrameMaxZ > 0.0f) {
                zf = sFrameMaxZ * (1.0f + 1.0f / 256.0f);
            } else {
                if (sSkyZ < 1.0e-5f) sSkyZ *= 1.0f + 1.0f / 4096.0f;
                zf = sSkyZ;
            }
            pvr_poly_cxt_t cxt;
            pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
            cxt.gen.culling = PVR_CULLING_NONE;
            cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
            cxt.gen.specular = 0;
            cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
            cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
            pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
            pvr_poly_compile(&hdr, &cxt);
            if (tr_defer_quad_2d(&hdr, x0, y0, x1 + 2.0f * SCREEN_SCALE, y1 + 2.0f * SCREEN_SCALE,
                                 zf, 0.0f, 0.0f, 0.0f, 0.0f, fargb)) {
                PROF_END(sPF_Draw2D);
                return;
            }
        }
        /* Full screen, or the whole scissor of a letterboxed frame (full width, at least half
           the height): Twinmold's intro paints its sky out with the fog colour inside the
           cutscene bars, and the deferred skybox pass drew the purple sky back over it. */
        int coversView = (x0 <= 0.0f && y0 <= 0.0f &&
                          x1 + 2.0f * SCREEN_SCALE >= (float)DC_FB_W && y1 + 2.0f * SCREEN_SCALE >= (float)DC_FB_H) ||
                         (sScisActive && sPvrScisX1 <= 0 && sPvrScisX2 >= DC_FB_W &&
                          2 * (sPvrScisY2 - sPvrScisY1) >= DC_FB_H &&
                          x0 <= (float)sPvrScisX1 && y0 <= (float)sPvrScisY1 &&
                          x1 + 2.0f * SCREEN_SCALE >= (float)sPvrScisX2 && y1 + 2.0f * SCREEN_SCALE >= (float)sPvrScisY2);
        if (sPvrCurrentList == PVR_LIST_OP_POLY && !sPvrOnTrList && a == 255 && coversView) {
            sMtxCut = sMultiTexVertCount; /* covers everything deferred so far (see sMtxCut) */
            sPtCut = sPtVertCount;
            sTrCut = sTrVertCount;
        }
        pvr_submit_quad_col(x0, y0, x1 + 2.0f * SCREEN_SCALE, y1 + 2.0f * SCREEN_SCALE, z, fargb);
    }
    PROF_END(sPF_Draw2D);
}

static TexHandle sBgCachedTexID = 0;
static u32 sBgCachedAddr = 0;
static float sBgCachedUScale = 1.0f;
static float sBgCachedVScale = 1.0f;
static int sBgCachedPW = 0, sBgCachedPH = 0;

static void handle_bg_impl(u32 w0, u32 w1);
#ifdef DC_BOOT_TRACE
static u32 sDbg_handle_bg_n;
static uint64_t sDbg_handle_bg_ns;
#endif
static void handle_bg(u32 w0, u32 w1) {
#ifdef DC_BOOT_TRACE
    uint64_t _t = timer_ns_gettime64();
    handle_bg_impl(w0, w1);
    sDbg_handle_bg_n++;
    sDbg_handle_bg_ns += timer_ns_gettime64() - _t;
#else
    handle_bg_impl(w0, w1);
#endif
}
static void handle_bg_impl(u32 w0, u32 w1) {
    PROF_BEGIN(sPF_Draw2D);

    uObjBg* bg = (uObjBg*)pc_resolve_addr(w1);
    if (!bg) {
        PROF_END(sPF_Draw2D);
        return;
    }
    int imgW = bg->b.imageW >> 2;
    int imgH = bg->b.imageH >> 2;
    u32 fmt = bg->b.imageFmt;
    u32 siz = bg->b.imageSiz;

    TexHandle texID = 0;
    float u_scale = 1.0f, v_scale = 1.0f;
    int bg_pw = 8, bg_ph = 8;

    if (fmt == G_IM_FMT_RGBA && siz == G_IM_SIZ_16b) {
        u32 srcAddr = (u32)(uintptr_t)bg->b.imagePtr;

        if (sBgCachedTexID && sBgCachedAddr == srcAddr) {
            texID = sBgCachedTexID;
            u_scale = sBgCachedUScale;
            v_scale = sBgCachedVScale;
            bg_pw = sBgCachedPW;
            bg_ph = sBgCachedPH;
        } else {
            void* src_data = pc_resolve_addr(srcAddr);
            if (!src_data) { PROF_END(sPF_Draw2D); return; }

            u16* pixels = (u16*)src_data;
            u32 pw = 1;
            while (pw < (u32)imgW) pw <<= 1;
            u32 ph = 1;
            while (ph < (u32)imgH) ph <<= 1;
            if (pw > 512) pw = 512;
            if (ph > 512) ph = 512;

            u_scale = (float)imgW / (float)pw;
            v_scale = (float)imgH / (float)ph;

            if (pw * ph > TEXBUF_TEXELS) {
                if (sOomLogged < 64) { sOomLogged++; printf("PVROOM: bg %ux%u exceeds texbuf\n", (unsigned)pw, (unsigned)ph); }
                PROF_END(sPF_Draw2D);
                return;
            }
            u16* tex_data = sTexDataBuf;
            for (u32 i = 0; i < (u32)(imgW * imgH); i++) {
                u16 col16 = pixels[i];
                tex_data[i] = ((col16 & 1) << 15) | (col16 >> 1);
            }

            vismono_bake_texels(tex_data, (u32)(imgW * imgH), PVR_TXRFMT_ARGB1555);

            if ((u32)imgW != pw || (u32)imgH != ph)
                pad_texture_to_pow2(tex_data, imgW, imgH, pw, ph);

            if (sBgCachedTexID) pvr_mem_free(sBgCachedTexID);
            pvr_ptr_t pvr_tex = pvr_mem_malloc(pw * ph * 2);
            if (!pvr_tex) { pvrOOM = 1; if (sOomLogged < 64) { sOomLogged++; printf("PVROOM: 2D/bg alloc %u B failed\n", (unsigned)(pw * ph * 2)); } PROF_END(sPF_Draw2D); return; }
            /* TWIDDLED to match the (now-twiddled) header at the cxt below — pw/ph
               are pow2, and this only re-uploads when the background changes. */
            pvr_txr_load_ex(tex_data, pvr_tex, pw, ph, PVR_TXRLOAD_16BPP);
            texID = pvr_tex;
            bg_pw = pw;
            bg_ph = ph;
            sBgCachedPW = pw;
            sBgCachedPH = ph;
            sBgCachedTexID = texID;
            sBgCachedAddr = srcAddr;
            sBgCachedUScale = u_scale;
            sBgCachedVScale = v_scale;
        }
    } else {
        TextureCacheEntry* entry = get_texture((u32)(uintptr_t)bg->b.imagePtr, fmt, siz, imgW, imgH, imgW, G_TX_CLAMP,
                            G_TX_CLAMP, 0, 0);
        if (!entry) {
            PROF_END(sPF_Draw2D);
            return;
        }

        get_texture_uv_scale(entry, &u_scale, &v_scale);
        {
            bg_pw = entry->pow2Info.padded_w;
            bg_ph = entry->pow2Info.padded_h;
        }
    }

    flush_triangles();

    {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_txr(&cxt, sPvrCurrentList,
                          PVR_TXRFMT_ARGB1555,// | PVR_TXRFMT_NONTWIDDLED,
                          bg_pw, bg_ph,
                          texID,
                          pvr_tex_filter());
        cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;//ENABLE;
        pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
        pvr_poly_compile(&hdr, &cxt);
        SHZ_PREFETCH(&hdr);
        shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
        sPvrFrameBytes += 32;
        /* Pause backdrop: the S2DEX background quad never goes through
           emit_triangle_fast, so it missed the vertex dim and stayed at full
           brightness behind the menu. This path is ONLY the JPEG-decoded
           backgrounds -- a few shop interiors and some outdoor scenes (Market
           outskirts / Hyrule Castle grounds). Most "prerendered-looking" indoor
           rooms, Link's house included, are ordinary skybox geometry and dim
           through the normal vertex path. */
        u32 bg_argb = 0xFFFFFFFFu;
        if (sPauseBackdropZ && sPauseBackdropDim < 255) {
            u32 d = sPauseBackdropDim;
            bg_argb = 0xFF000000u | (d << 16) | (d << 8) | d;
        }
        pvr_submit_quad_tex(0, 0, DC_FB_W, DC_FB_H, 0.0001f, 0, 0, u_scale, v_scale, bg_argb, 0);
    }
    PROF_END(sPF_Draw2D);
}

float gl_fog_start = 0.0f;
float gl_fog_end = 0.0f;

// the following isn't very rigorous
// I eyeballed it and tweaked the `a` param until it seemed almost right
// and still need to scale it more per-level in `gfx_gldc` when setting gl fog params
static inline float exp_map_0_1000_f(float x) {
    const float a = 138.62943611198894f;
    if (x <= 0.0f)
        return 0.0f;
    if (x >= 1000.0f)
        return x * 1.01f; // 1000.0f;

    const float t = x * 0.001f;
    const float num = expm1f(a * (t - 1.0f));
    const float den = expm1f(-a);
    return 1000.0f * (1.0f - shz_divf(num, den));
}

static void pause_backdrop_draw(void) {
    pvr_poly_cxt_t cxt;
    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;

    if (!sPauseCapValid || sPauseCapTex == NULL || sPauseCapThisFrame) {
        return;
    }
    pvr_poly_cxt_txr(&cxt, sPvrCurrentList, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, PAUSECAP_TEX_W,
                     PAUSECAP_TEX_H, sPauseCapTex, PVR_FILTER_BILINEAR);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.clip_mode = PVR_USERCLIP_DISABLE;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.txr.env = PVR_TXRENV_MODULATE;
    pvr_poly_compile(&hdr, &cxt);
    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
    sPvrFrameBytes += 32;
    pvr_submit_quad_tex(0.0f, 0.0f, (float)DC_FB_W, (float)DC_FB_H, 1.0e-6f, 0.0f, 0.0f,
                        (float)DC_FB_W / PAUSECAP_TEX_W, (float)DC_FB_H / PAUSECAP_TEX_H, 0xFFFFFFFFu, 0);
    sPauseCapUsed = 1;
    sPvrNeedHeader = 1;
    sPvrColDirty = 1;
    sPvrTexDirty = 1;
}

#ifdef DC_PROFILE
/* Profile report on the TV while paused (src/dreamcast/dc_prof.c builds the lines). Drawn
   with KOS's built-in 8x16 minifont into a 512x512 ARGB4444 texture, one 16-pixel line at
   a time, and shown as the last punch-through quad of the frame. The texture (512 KB VRAM)
   exists only while the report is up. */
#include <dc/minifont.h>
#define PROFTXT_W 512
#define PROFTXT_H 512
static pvr_ptr_t sProfTxt;
static int sProfTxtGen = -1;

static void prof_overlay_draw(void) {
    extern int DcProf_ReportLines(const char** lines, int max);
    extern int DcProf_ReportGen(void);
    static uint16_t __attribute__((aligned(32))) row[PROFTXT_W * 16];
    const char* lines[PROFTXT_H / 16];
    int n = DcProf_ReportLines(lines, PROFTXT_H / 16);
    pvr_poly_cxt_t cxt;
    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;

    if (n <= 0) {
        if (sProfTxt != NULL) {
            pvr_wait_ready(); /* last frame's render may still read it */
            pvr_mem_free(sProfTxt);
            sProfTxt = NULL;
            sProfTxtGen = -1;
        }
        return;
    }
    if (sProfTxt == NULL) {
        sProfTxt = pvr_mem_malloc(PROFTXT_W * PROFTXT_H * 2);
        if (sProfTxt == NULL) return;
        sProfTxtGen = -1;
    }
    if (sProfTxtGen != DcProf_ReportGen()) {
        sProfTxtGen = DcProf_ReportGen();
        for (int r = 0; r < PROFTXT_H / 16; r++) {
            /* lines on a dark translucent panel, the rest of the texture clear */
            uint16_t bg = (r < n + 1) ? 0xF000 : 0x0000; /* PT: alpha-tested, so solid */
            for (int k = 0; k < PROFTXT_W * 16; k++) row[k] = (k % PROFTXT_W) < 344 ? bg : 0;
            if (r >= 1 && r <= n) minifont_draw_str(row + 4, PROFTXT_W, lines[r - 1]);
            pvr_txr_load(row, (uint8_t*)sProfTxt + r * PROFTXT_W * 16 * 2, PROFTXT_W * 16 * 2);
        }
    }
    pvr_dr_init(&sDrState);
    pvr_poly_cxt_txr(&cxt, PVR_LIST_PT_POLY, PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_NONTWIDDLED, PROFTXT_W, PROFTXT_H,
                     sProfTxt, PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.clip_mode = PVR_USERCLIP_DISABLE;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
    pvr_poly_compile(&hdr, &cxt);
    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
    /* bottom-right corner, inside the TV's title-safe area (overscan crops the edges); the
       panel is the texture's top-left 344 x (n+1)*16 pixels, the rest is transparent */
    float px = (float)DC_FB_W - 40.0f - 344.0f;
    float py = (float)DC_FB_H - 32.0f - (float)((n + 1) * 16);
    pvr_submit_quad_tex(px, py, px + PROFTXT_W, py + PROFTXT_H, 1.0e5f, 0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu, 0);
}
#endif

static void walk_dl_body(Gfx* dl, int depth);
static void walk_dl_cull(Gfx* dl, int depth);
static void walk_dl(Gfx* dl, int depth) {
#ifdef DC_PROFILE
    if (depth >= 0 && depth < 18) {
        const int saved = sDlDepth;
        sDlDepth = depth;
        sDlIn[depth] = sDlOff[depth] = 0;
        walk_dl_cull(dl, depth);
        if (sDlIn[depth] > 0) {
            sTriCull.dls++;
            if (sDlOff[depth] == sDlIn[depth]) {
                sTriCull.wholeOffDls++;
                sTriCull.wholeOffTris += sDlIn[depth];
#if DC_AUTOCULL
                {
                    const DlCull* e = dlcull_find(dl);
                    const int k = !e ? 0 : e->state == 2 ? (e->why ? e->why : 1) : e->state == 0 ? 6 : 7;
                    sOffWhyTris[k] += sDlIn[depth];
                    sOffWhyDls[k]++;
                }
#endif
            }
        }
        sDlDepth = saved;
        return;
    }
#endif
    walk_dl_cull(dl, depth);
}
#ifdef DC_HORSE_LOG
int gDcHorseBracket;
static u32 sHorseDls, sHorseSkipped, sHorseLearning, sHorseNever, sHorseSrcMiss;
#endif
static void walk_dl_cull(Gfx* dl, int depth) {
#if DC_AUTOCULL
    if (!dl || ((uintptr_t)dl & 3) != 0 || sDlSkipGeo) { /* inside a skipped list: no learning */
        walk_dl_body(dl, depth);
        return;
    }
    DlCull* const e = dlcull_entry(dl);
    DlCull* const saved = sDlCur;
#ifdef DC_HORSE_LOG
    if (gDcHorseBracket && e) {
        sHorseDls++;
        if (e->state == 0) sHorseLearning++;
        if (e->state == 2) sHorseNever++;
        if (e->state == 1 && !e->hasMtx && (uintptr_t)pc_resolve_addr(dl[e->firstVtx].words.w1) != e->vtx0) sHorseSrcMiss++;
    }
#endif
    /* A list with its own matrices (skinned limbs) is tested by scanning all its vertex batches,
       which costs about as much as a few vertices each time. Once such a list has been visible
       on 8 tests in a row, test it every 4th frame only (on the others it is drawn: culling is
       optional, so this never drops anything). `seen` counts the streak once learning is over. */
    int cullTest = 1;
    if (e && e->state == 1 && e->hasMtx && e->seen >= 8 &&
        ((sDlCullClearFrame + ((u32)(uintptr_t)dl >> 5)) & 3) != 0)
        cullTest = 0;
    if (e && e->state == 1 && cullTest && e->hasMtx && !dlcull_mtx_offscreen(dl)) {
        if (e->seen < 255) e->seen++;
        cullTest = 0; /* tested: visible */
    }
    if (e && e->state == 1 && cullTest && (e->hasMtx ? (e->seen = 0, 1) : dlcull_offscreen(e, dl))) {
#ifdef DC_HORSE_LOG
        if (gDcHorseBracket) sHorseSkipped++;
#endif
#ifdef DC_PROFILE
        sDlCullSkipped++;
#endif
        sDlCur = e;
        sDlSkipGeo = 1;
        walk_dl_body(dl, depth);
        sDlSkipGeo = 0;
        sDlCur = saved;
        return;
    }
    sDlCur = e;
    if (e) e->hasTri = 0;
    walk_dl_body(dl, depth);
    if (e && e->state == 0 && e->hasVtx && e->hasTri && ++e->seen >= 2) e->state = 1;
    sDlCur = saved;
#else
    walk_dl_body(dl, depth);
#endif
}
#ifdef DC_TEST_STATESKIP
u32 gDcTestPollNow;
#endif
#ifdef DC_CMD_STATS
u32 gDcCmdN[256], gDcCmdSame[256], gDcCmdLast0[256], gDcCmdLast1[256];
#endif
static void walk_dl_body(Gfx* dl, int depth) {
    __builtin_prefetch(dl);

    if (!dl || depth > 16)
        return;

    /* A malformed branch target (a G_DL/G_BRANCH_Z whose resolved address is
       misaligned) makes the first `dl[i].words.w0` read fault with a CPU address
       error (SH4 evt 0x0E0). Gfx is 8 bytes / 4-aligned, so a non-4-aligned dl is
       garbage — skip it and log the culprit once instead of crashing. (Guard lives
       at entry so it covers every call site with zero per-command cost.) */
    if (((uintptr_t)dl & 3) != 0) {
        static void* sLastBadDl = NULL;
        if (dl != sLastBadDl) {
            sLastBadDl = dl;
            printf("walk_dl: misaligned DL %p (depth=%d) — skipped\n", (void*)dl, depth);
        }
        return;
    }

    /* The command after the last triangle or vertex load in this list. A triangle reuses the
       cached triangle setup (sTriSetupOk) only when it directly follows one of those: any
       other command in between may have changed the draw state. Checked on geometry commands
       only, so state commands pay nothing for it. */
    const Gfx* geoNext = NULL;
#define GEO_CHAIN()                              \
    do {                                         \
        if (&dl[i] != geoNext) sTriSetupOk = sInvisOk = 0; \
        geoNext = &dl[i + 1];                    \
    } while (0)
    for (int i = 0; ; i++) {
        /* Runaway guard: MM's display lists are far shorter. A list read from a bad disc
           sector (zeroed or garbage, no G_ENDDL) walked memory until the console hung on a
           static frame; now it costs one frame. */
        if (i >= 65536) {
            static u32 sRunawayLogged;
            if (sRunawayLogged++ < 4) printf("walk_dl: DL %p ran past 65536 commands, stopped\n", (void*)dl);
            return;
        }
        u32 w0 = dl[i].words.w0;
        u8 cmd = (w0 >> 24) & 0xFF;

#ifndef DC_NO_DL_PREFETCH
        /* The command stream is read once a frame (~80 KB in Clock Town) and mostly misses the
           operand cache on the console: fetch the line 8 commands ahead (one 32-byte line holds
           4 commands, so every 4th command). A prefetch never faults. */
        if ((i & 3) == 0) __builtin_prefetch(&dl[i + 8]);
#endif

        /* Fast-skip N64 sync/noop commands — ~1600/frame, pure overhead on DC */
        if (cmd == G_RDPPIPESYNC || cmd == G_RDPLOADSYNC ||
            cmd == G_RDPTILESYNC || 
            cmd == G_RDPFULLSYNC ||
            cmd == G_NOOP || cmd == G_SETCIMG || cmd == G_SETZIMG)
            continue;

        u32 w1 = dl[i].words.w1;
        void* target;

        /* Custom DC-only DL op: "BLND" sentinel (full-word w0, never a real GBI
           command). w1 selects the sub-op. "DFLS" toggles the damage-flash fog-
           color redirect; on the rising edge, arm capture of the next fog color. */
#ifdef DC_PROFILE
        if (sProfInRoom) sProfRoomCmd[cmd]++;
#endif
        if (w0 == 0x424C4E44u) {
            if (w1 == 0x44464C53u || w1 == 0x44464C31u || w1 == 0x44464C30u) {
                /* 'DFLS' toggles, 'DFL1'/'DFL0' set (include/dc/dc_gfx_ext.h) */
                u8 was = sDamageFlash;

                sDamageFlash = (w1 == 0x44464C53u) ? !sDamageFlash : (w1 == 0x44464C31u);
                if (sDamageFlash && !was) sDamageCapture = 1;
                if (sDamageFlash == was) continue;
                /* fog_type lives in the poly header — force a rebuild so the flag's
                   transition (fog off entering, on again leaving) actually lands. */
                sPvrColDirty = 1;
                sPvrTexDirty = 1;
                sPvrNeedHeader = 1;
            } else if (w1 == 0x4C4E5331u) {
                /* 'LNS1': lens-actor bracket begin (only if a mask armed the circle) */
                if (sLensMaskSeen) {
                    flush_triangles();
                    sPtBuffering = 0;
                    sTrBuffering = 1;
                    sLensBracket = 1;
                    sPvrNeedHeader = 1;
                }
            } else if (w1 == 0x4C4E5330u) {
                /* 'LNS0': lens-actor bracket end */
                if (sLensBracket) {
                    flush_triangles();
                    sLensBracket = 0;
                    sPvrNeedHeader = 1;
                }
            } else if (w1 == 0x564D4F46u) {
                /* 'VMOF': where the N64 runs its VisMono pass (z_play.c): it desaturates the
                   framebuffer drawn so far, so what comes after (the text box, the letterbox)
                   keeps its colours. Stop the transform for the rest of the frame. */
                if (sVisMonoCur) {
                    flush_triangles();
                    sVisMonoCur = 0;
                    sEmitCacheDirty = 1;
                    sCombCacheDirty = 1;
                    sCcVer++;
                    sPvrTexDirty = 1;
                    sPvrColDirty = 1;
                    sPvrNeedHeader = 1;
                }
#ifdef DC_HORSE_LOG
            } else if (w1 == 0x48525331u || w1 == 0x48525330u) {
                extern int gDcHorseBracket;
                gDcHorseBracket = (w1 == 0x48525331u);
#endif
            } else if (w1 == 0x53545231u || w1 == 0x53545230u) {
                /* 'STR1' / 'STR0': night-sky stars bracket (see sStarBracket) */
                flush_triangles();
                sStarBracket = (w1 == 0x53545231u);
            } else if (w1 == 0x4D424C52u) {
                /* 'MBLR': motion blur (see sMbTex) */
                motion_blur_split();
            } else if (w1 == 0x50424754u) {
                /* 'PBGT': draw the captured pause backdrop full-screen, first and with no
                   depth write, so everything after it (the menu) draws over it */
                flush_triangles();
                pause_backdrop_draw();
            } else if (w1 == 0x50424731u) {
                /* 'PBG1': pause-backdrop depth squash on (world sorts behind menu) */
                flush_triangles();
                sPauseBackdropZ = 1;
            } else if (w1 == 0x50424730u) {
                /* 'PBG0': pause-backdrop depth squash off */
                flush_triangles();
                sPauseBackdropZ = 0;
                sPauseBackdropDim = 255;
            } else if ((w1 & 0xFFFF0000u) == 0x50440000u) {
                /* 'PD'+level: pause-backdrop brightness (low byte, 0..255) */
                flush_triangles();
                sPauseBackdropDim = w1 & 0xFFu;
                pvr_fog_register_update();   /* fog colour was set before this marker */
            } else if (w1 == 0x4D454E31u) {
                /* 'MEN1': pause menu pages near-depth bias on (over the world) */
                flush_triangles();
                sPauseMenuNear = 1;
                sMenuLayer = 0;
                sMenuContent = 0;
            } else if (w1 == 0x4D454E30u) {
                /* 'MEN0': pause menu pages near-depth bias off */
                flush_triangles();
                sPauseMenuNear = 0;
            } else if (w1 == 0x55494E31u) {
                /* 'UIN1': pause UI overlay near-depth bias on (labels over pages) */
                flush_triangles();
                sPauseUINear = 1;
            } else if (w1 == 0x55494E30u) {
                /* 'UIN0': pause UI overlay near-depth bias off */
                flush_triangles();
                sPauseUINear = 0;
            } else if ((w1 & 0xFFFFFF00u) == 0x50472000u) {
                /* 'PG '+n: kaleido page CONTENTS start (0..3), 0xFF = none (after
                   DrawPages). */
                flush_triangles();
                /* Contents tier: fires right after the page's background sections.
                   0xFF (after DrawPages) drops back to the surface tier. */
                sMenuContent = ((w1 & 0xFF) == 0xFF) ? 0 : 1;
                sMenuLayer = ((w1 & 0xFF) == 0xFF) ? 0 : MENU_CONTENT_BASE;
            } else if ((w1 & 0xFFFFFF00u) == 0x50532000u) {
                /* 'PS '+n: page SURFACE start (before its background sections) */
                flush_triangles();
                sMenuContent = 0;
                sMenuLayer = 0;
            }
            continue;
        }

#ifdef DC_RUN_STATS
        /* test: runs of consecutive state commands, by opcode sequence, static lists vs this frame's
           pool; printed every 300 frames (top sequences) */
        {
            static const u8 sIsState[256] = { [G_SETTIMG] = 1, [G_SETTILE] = 1, [G_SETTILESIZE] = 1, [G_LOADBLOCK] = 1,
                [G_LOADTILE] = 1, [G_LOADTLUT] = 1, [G_SETCOMBINE] = 1, [G_SETPRIMCOLOR] = 1, [G_SETENVCOLOR] = 1,
                [G_SETOTHERMODE_H] = 1, [G_SETOTHERMODE_L] = 1, [G_RDPSETOTHERMODE] = 1, [G_TEXTURE] = 1,
                [G_GEOMETRYMODE] = 1, [G_SETFOGCOLOR] = 1, [G_SETPRIMDEPTH] = 1 };
            extern void DcRunStats_Cmd(int isState, u8 cmd, int pool);
            DcRunStats_Cmd(sIsState[cmd], cmd, dlcull_in_pool(dl));
        }
#endif
#ifdef DC_TEST_STATESKIP
        /* test only (the picture is wrong): from input poll 500, skip every texture/combiner/colour/
           other-mode command in static display lists (not this frame's gfx pool), keeping geometry,
           matrices and lighting -- the most a replay cache of static lists could save */
        {
            extern u32 gDcTestPollNow;
            if (gDcTestPollNow >= 500 && !dlcull_in_pool(dl)) {
                switch (cmd) {
                    case G_SETTIMG: case G_SETTILE: case G_SETTILESIZE: case G_LOADBLOCK: case G_LOADTLUT:
                    case G_LOADTILE: case G_SETCOMBINE: case G_SETPRIMCOLOR: case G_SETENVCOLOR:
                    case G_SETOTHERMODE_H: case G_SETOTHERMODE_L: case G_TEXTURE: case G_SETFOGCOLOR:
                    case G_RDPSETOTHERMODE:
                        continue;
                    default:
                        break;
                }
            }
        }
#endif
#ifdef DC_CMD_STATS
        /* test: per opcode, how many commands repeat the last one of that opcode word for word */
        {
            extern u32 gDcCmdN[256], gDcCmdSame[256], gDcCmdLast0[256], gDcCmdLast1[256];
            gDcCmdN[cmd]++;
            if (gDcCmdLast0[cmd] == w0 && gDcCmdLast1[cmd] == w1) gDcCmdSame[cmd]++;
            gDcCmdLast0[cmd] = w0;
            gDcCmdLast1[cmd] = w1;
        }
#endif
        switch (cmd) {
            case G_VTX:
                GEO_CHAIN();
#if defined(DC_BOOT_TRACE) || defined(DC_PIXEL_TRACE)
                sDbgLastVtx = w1;
                sDbgLastDl = (uintptr_t)dl;
#endif
#if DC_AUTOCULL
                {
                    const int n = (w0 >> 12) & 0xFF;
                    const int v0 = ((w0 >> 1) & 0x7F) - n;
                    if (v0 >= 0 && v0 + n <= UCODE_MAX_VERTS) {
                        const uintptr_t tag = (uintptr_t)sDlCur | (uintptr_t)(sDlSkipGeo != 0);
                        for (int k = v0; k < v0 + n; k++) sSlotTag[k] = tag;
                    }
                    if (sDlSkipGeo) {
#ifdef DC_PROFILE
                        sDlCullSkippedVtx += n;
#endif
                        break;
                    }
                    if (sDlCur) dlcull_learn_vtx(sDlCur, i, w0, w1);
                }
#endif
                cc_update_state();
                handle_vtx(w0, w1);
                break;
            case G_TRI1:
                GEO_CHAIN();
#if DC_AUTOCULL
                if (sDlSkipGeo) break;
#endif
                push_triangle(((w0 >> 16) & 0xFF) >> 1, ((w0 >> 8) & 0xFF) >> 1, (w0 & 0xFF) >> 1);
                break;
            case G_TRI2:
                GEO_CHAIN();
#if DC_AUTOCULL
                if (sDlSkipGeo) break;
#endif
#ifdef DC_EMIT_STATS
                {
                    /* would a 4-vertex strip serve this pair? both on the fast path, one shared edge */
                    const u32 f0 = gDcEs[0];
                    push_triangle(((w0 >> 16) & 0xFF) >> 1, ((w0 >> 8) & 0xFF) >> 1, (w0 & 0xFF) >> 1);
                    const u32 f1 = gDcEs[0];
                    push_triangle(((w1 >> 16) & 0xFF) >> 1, ((w1 >> 8) & 0xFF) >> 1, (w1 & 0xFF) >> 1);
                    const u32 f2 = gDcEs[0];
                    const int a0 = (w0 >> 17) & 0x7F, a1 = (w0 >> 9) & 0x7F, a2 = (w0 >> 1) & 0x7F;
                    const int b0 = (w1 >> 17) & 0x7F, b1 = (w1 >> 9) & 0x7F, b2 = (w1 >> 1) & 0x7F;
                    const int shared = (a0 == b0 || a0 == b1 || a0 == b2) + (a1 == b0 || a1 == b1 || a1 == b2) +
                                       (a2 == b0 || a2 == b1 || a2 == b2);
                    gDcEsPairs++;
                    if (f1 - f0 == 1 && f2 - f1 == 1) {
                        gDcEsPairsFast++;
                        if (shared == 2) gDcEsPairsQuad++;
                    }
                }
#else
                push_triangle(((w0 >> 16) & 0xFF) >> 1, ((w0 >> 8) & 0xFF) >> 1, (w0 & 0xFF) >> 1);
                push_triangle(((w1 >> 16) & 0xFF) >> 1, ((w1 >> 8) & 0xFF) >> 1, (w1 & 0xFF) >> 1);
#endif
                break;
            case G_QUAD:
                GEO_CHAIN();
#if DC_AUTOCULL
                if (sDlSkipGeo) break;
#endif
                push_triangle(((w0 >> 16) & 0xFF) >> 1, ((w0 >> 8) & 0xFF) >> 1, (w0 & 0xFF) >> 1);
                push_triangle(((w1 >> 16) & 0xFF) >> 1, ((w1 >> 8) & 0xFF) >> 1, (w1 & 0xFF) >> 1);
                break;
            case G_MTX:
#if DC_AUTOCULL
                /* a modelview load (no push, no multiply) keeps the list testable, by
                   dlcull_mtx_offscreen; anything else rules it out */
                if (sDlCur) {
                    if ((w0 & G_MTX_LOAD) && !(w0 & G_MTX_PROJECTION) && (w0 & G_MTX_PUSH) && !DC_NO_MTX_CULL)
                        sDlCur->hasMtx = 1;
                    else
                        dlcull_never_why(sDlCur, DLWHY_MTX);
                }
#endif
                PROF_CAND_WHY(WHY_MTX);
                handle_mtx(w0, w1);
                break;
            case G_POPMTX:
#if DC_AUTOCULL
                dlcull_never_why(sDlCur, DLWHY_POPMTX);
#endif
                PROF_CAND_WHY(WHY_MTX);
                handle_popmtx(w1);
                break;
            case G_GEOMETRYMODE: {
                flush_triangles();
                u32 prevCull = sGeometryMode & (G_CULL_FRONT | G_CULL_BACK);
                u32 prevFog = sGeometryMode & (G_FOG);
                handle_cleargeometrymode(~w0);
                handle_setgeometrymode(w1);
                if ((sGeometryMode & (G_CULL_FRONT | G_CULL_BACK)) != prevCull) {
                    sPvrColDirty = 1;
                    sPvrTexDirty = 1;
                }
                if ((sGeometryMode & (G_FOG)) != prevFog) {
                    sPvrColDirty = 1;
                    sPvrTexDirty = 1;
                }
                break;
            }
            case G_MOVEMEM: {
                PROF_CAND_WHY(WHY_MOVEMEM);
                int idx = w0 & 0xFF;
                if (idx == G_MV_VIEWPORT) {
                    Vp* vp = (Vp*)pc_resolve_addr(w1);
                    if (vp) {
                        flush_triangles();
                        sViewportScaleX = vp->vp.vscale[0] / 4.0f;
                        sViewportScaleY = vp->vp.vscale[1] / 4.0f;
                        sViewportTransX = vp->vp.vtrans[0] / 4.0f;
                        sViewportTransY = vp->vp.vtrans[1] / 4.0f;
                    }
                } else if (idx == G_MV_LIGHT) {
                    handle_light(w0, w1);
                }
            } break;
            case G_SETSCISSOR: {
                flush_triangles();
                u32 xl = (w0 >> 12) & 0xFFF;
                u32 yl = w0 & 0xFFF;
                u32 xh = (w1 >> 12) & 0xFFF;
                u32 yh = w1 & 0xFFF;
                int x = xl / 4;
                int y = yl / 4;
                int width = (xh / 4) - x;
                int height = (yh / 4) - y;
                /* PVR user tile clip - 32px tile granularity */
                sPvrScisX1 = x * SCREEN_SCALE_I; sPvrScisY1 = y * SCREEN_SCALE_I;
                sPvrScisX2 = (x + width) * SCREEN_SCALE_I; sPvrScisY2 = (y + height) * SCREEN_SCALE_I;
                pvr_submit_user_clip(sPvrScisX1, sPvrScisY1, sPvrScisX2, sPvrScisY2);
                sScisActive = (sPvrScisX1 > 0 || sPvrScisY1 > 0 || sPvrScisX2 < DC_FB_W || sPvrScisY2 < DC_FB_H);
            } break;
            case G_MOVEWORD:
                PROF_CAND_WHY(WHY_MOVEWORD);
#ifdef DC_REGION_TRACE
                if (sDbgFrameNo == 200 && ((w0 >> 16) & 0xFF) == G_MW_NUMLIGHT)
                    printf("NUMLIGHT %u\n", (unsigned)(w1 / 24));
#endif
                if (((w0 >> 16) & 0xFF) == G_MW_SEGMENT) {
                    int seg = (w0 & 0xFFFF) >> 2;
                    if (seg < 16)
                        gSegments[seg] = w1;
                } else if (((w0 >> 16) & 0xFF) == G_MW_NUMLIGHT) {
                    handle_setnum_lights(w1);
                } else if (((w0 >> 16) & 0xFF) == G_MW_FOG) {
                    sFogMul = (int16_t) (w1 >> 16);
                    sFogOfs = (int16_t) w1;
                    sFogChanged = 1;
#ifdef DC_BOOT_TRACE
                    if ((sFrameCount % 60) == 0) {
                        printf("FOGTRACE frame %d factor mul %d ofs %d\n", sFrameCount, (int)sFogMul, (int)sFogOfs);
                    }
#endif
                }
                break;
            case G_DL:
#if DC_AUTOCULL
                dlcull_never_why(sDlCur, DLWHY_DL); /* leaf lists only */
#endif
                target = pc_resolve_addr(w1);
                __builtin_prefetch(target);
                /* OPA->XLU boundary = branch into the XLU buffer. Switch OP->TR
                   once; flush the blends deferred from OPA (shadows etc.) so they
                   composite first on TR (matches N64 OPA-before-XLU order); then
                   stop deferring so XLU blends render live on TR. */
                if (gXluDLStart && target == (void*)gXluDLStart) {
                    pvr_ensure_tr_list();
                    flush_deferred_tr();
                    sTrBuffering = 0;
                }
#ifdef DC_PROFILE
                /* room meshes are called through segment 3: time them apart (renderer share of
                   static room geometry vs actors and effects) */
                if (target) {
                    const int room = (w1 >> 24) == 3 && !sProfInRoom;
                    /* replay-cache candidate (#5 dry run): a call from this frame's gfx pool
                       into static data (object/room segments) */
                    const int cand = !sProfCand && prof_in_pool(dl) && !prof_in_pool(target);
                    u64 t0 = room ? timer_us_gettime64() : 0;
                    u32 tris0 = sDbgTriIn;

                    if (room) sProfInRoom = gDcProfInRoom = 1;
                    if (cand) { sProfCand = 1; sProfCandOk = 1; sProfCandWhy = 0; }
                    walk_dl((Gfx*)target, depth + 1);
                    if (cand) {
                        gDcProfCandTris += sDbgTriIn - tris0;
                        if (sProfCandOk) gDcProfCandOkTris += sDbgTriIn - tris0;
                        for (int b = 0; b < 12; b++)
                            if (sProfCandWhy & (1u << b)) gDcProfWhyTris[b] += sDbgTriIn - tris0;
                        if (!(sProfCandWhy & ~((1u << WHY_PT) | (1u << WHY_TR) | (1u << WHY_LIGHT) | (1u << WHY_CLIP) |
                                               (1u << WHY_MTX) | (1u << WHY_MOVEWORD))))
                            gDcProfV2Tris += sDbgTriIn - tris0;
                        sProfCand = 0;
                    }
                    if (room) {
                        sProfInRoom = gDcProfInRoom = 0;
                        gDcProfRoomUs += (u32)(timer_us_gettime64() - t0);
                        gDcProfRoomTris += sDbgTriIn - tris0;
                    }
                } else
#endif
                if (target)
                    walk_dl((Gfx*)target, depth + 1);
                if ((w0 >> 16) & 0xFF)
                    return;
                break;
            case G_ENDDL:
                return;
            case G_CULLDL: {
                /* AND all clip codes in vertex range — if non-zero, all verts
                   are outside the same frustum plane → skip rest of this DL */
                int vstart = (w0 & 0xFFFF) >> 1;
                int vend = (w1 & 0xFFFF) >> 1;
                if (vstart < UCODE_MAX_VERTS && vend < UCODE_MAX_VERTS && vend >= vstart) {
                    uint8_t andCode = 0xFF;
                    for (int ci = vstart; ci <= vend; ci++)
                        andCode &= sVertexClipCodes[ci];
                    /* Every clip code is a half-space outside the frustum (x/y sides, near and far
                       z, w < 0 behind the eye), so a box whose corners all share one is invisible.
                       Testing only the side planes (0x0F) left room chunks behind the camera to be
                       transformed and then rejected a triangle at a time. -DDC_CULLDL_XY_ONLY
                       restores the old test. */
#ifdef DC_CULLDL_XY_ONLY
                    if (andCode & 0x0F)
#else
                    if (andCode & 0x7F)
#endif
                        return;
                }
            } break;
            case G_RDPHALF_1:
                sRdpHalf1 = w1;
                break;
            case G_RDPHALF_2:
                break;
            case G_BRANCH_Z: {
#if DC_AUTOCULL
                dlcull_never_why(sDlCur, DLWHY_BRANCHZ);
#endif
                /* gsSPBranchLessZraw(dl, v, dist): MM loads one vertex at an object's origin and
                   draws `dl` only if that vertex is within `dist` (an integer eye-space distance,
                   compared with the vertex's clip w by the Zelda microcode), else falls through
                   (usually to the end: the object is skipped at range). Always branching drew
                   every distant decoration (Termina Field: about a third of the triangles). */
                int bv = (w0 & 0xFFF) >> 1;
                int branch = 1;
                if (bv < UCODE_MAX_VERTS) {
                    branch = sClipSpace[bv][3] <= (float)(s32)w1;
                }
#ifdef DC_BOOT_TRACE
                if ((sDbgFrameNo % 200) == 0) {
                    static u32 sBzF, sBzN;
                    if (sBzF != sDbgFrameNo) { sBzF = sDbgFrameNo; sBzN = 0; }
                    if (sBzN++ < 12 && bv < UCODE_MAX_VERTS)
                        printf("BRANCHZ w0 %08X w1 %08X v %d clip z %.1f w %.1f zs16 %.0f branch %d\n", (unsigned)w0,
                               (unsigned)w1, bv, (double)sClipSpace[bv][2], (double)sClipSpace[bv][3],
                               0.0, branch);
                }
#endif
                if (!branch)
                    break; /* fall through to the next command (low detail) */
                target = pc_resolve_addr(sRdpHalf1);
                __builtin_prefetch(target);
                if (target)
                    walk_dl((Gfx*)target, depth + 1);
                return;
            }
            case G_TEXRECT:
            case G_TEXRECTFLIP:
                PROF_CAND_WHY(WHY_TEXRECT);
                if (i + 2 < 5000) {
                    u32 h1w0 = dl[i + 1].words.w0, h1w1 = dl[i + 1].words.w1;
                    u32 h2w0 = dl[i + 2].words.w0, h2w1 = dl[i + 2].words.w1;
                    if (((h1w0 >> 24) & 0xFF) == G_RDPHALF_1 && ((h2w0 >> 24) & 0xFF) == G_RDPHALF_2) {
                        draw_texrect(w0, w1, h1w1, h2w1, cmd == G_TEXRECTFLIP);
                        i += 2;
                    } else {
                        draw_texrect(w0, w1, h1w0, h1w1, cmd == G_TEXRECTFLIP);
                        i += 1;
                    }
                }
                break;
            case G_TEXTURE: {
                rsp.texture_scale_s = ((w1 >> 16) & 0xFFFF) * 0.03125f;
                rsp.texture_scale_t = (w1 & 0xFFFF) * 0.03125f;
                int texOn = (w0 >> 1) & 1;
                if (!texOn) {
                    flush_triangles();
                    sCurrentboundTexture = NULL;
                    sPvrColDirty = 1;
                }
            } break;
            case G_FILLRECT:
                handle_fillrect(w0, w1);
                break;
            case G_SETTIMG:
                sCurTexFmt = (w0 >> 21) & 0x7;
                sCurTexSiz = (w0 >> 19) & 0x3;
                sCurTexWidth = (w0 & 0xFFF) + 1;
                sCurTexAddr = w1;
                break;
            case G_SETPRIMCOLOR:
#ifndef DC_NO_REDUN_SKIP
                /* the colour and LOD fraction already in force (~half of them in Clock Town):
                   everything below would recompute the same values */
                {
                    const u64 k = ((u64)(w0 & 0xFF) << 32) | w1;
                    if (k == sPrimKey && !DC_REDUN_NO_COL) break;
                    sPrimKey = k;
                }
#endif
                sEmitCacheDirty = 1;
                sCombCacheDirty = 1;
                sCcColorVer++;
                sPrimLodFrac = (w0 & 0xFF) / 255.0f;  // lodfrac from bits[7:0]
                sPrimColor[0] = ((w1 >> 24) & 0xFF) / 255.0f;
                sPrimColor[1] = ((w1 >> 16) & 0xFF) / 255.0f;
                sPrimColor[2] = ((w1 >> 8) & 0xFF) / 255.0f;
                sPrimColor[3] = (w1 & 0xFF) / 255.0f;
                cc_update_state();
                recolor_update();
                if (sProdWanted) prod_tiles_changed();
                
                break;
            case G_SETENVCOLOR:
#ifndef DC_NO_REDUN_SKIP
                if ((u64)w1 == sEnvKey && !DC_REDUN_NO_COL) break;
                sEnvKey = w1;
#endif
                sEmitCacheDirty = 1;
                sCombCacheDirty = 1;
                sCcColorVer++;
                sEnvColor[0] = ((w1 >> 24) & 0xFF) / 255.0f;
                sEnvColor[1] = ((w1 >> 16) & 0xFF) / 255.0f;
                sEnvColor[2] = ((w1 >> 8) & 0xFF) / 255.0f;
                sEnvColor[3] = (w1 & 0xFF) / 255.0f;
                if (sEnvColor[0])
                cc_update_state();
                recolor_update();
                if (sProdWanted && sProdConst == PO_E) prod_tiles_changed();
                break;
            case G_SETFILLCOLOR:
                uint16_t col16 = (uint16_t) w1;
                uint32_t r = (col16 >> 11) & 0x1f;
                uint32_t g = (col16 >> 6) & 0x1f;
                uint32_t b = (col16 >> 1) & 0x1f;
                uint32_t a = col16 & 1;
                sFillColor[0] = r / 31.0f;
                sFillColor[1] = g / 31.0f;
                sFillColor[2] = b / 31.0f;
                sFillColor[3] = (float)a;
                break;
            case G_SETFOGCOLOR:
#ifdef DC_BOOT_TRACE
                if ((sFrameCount % 60) == 0) {
                    printf("FOGTRACE frame %d color %08X used=%d mul %d ofs %d\n", sFrameCount, (unsigned)w1,
                           !sFogColChanged, (int)sFogMul, (int)sFogOfs);
                }
#endif
                if (sDamageCapture) {
                    /* Grab this object's own fog color (e.g. Link's red flash)
                       for the per-vertex bake; bypasses the global-register gate
                       so it doesn't recolor the rest of the scene. */
                    sDamageR = (w1 >> 24) & 0xFF;
                    sDamageG = (w1 >> 16) & 0xFF;
                    sDamageB = (w1 >>  8) & 0xFF;
                    sDamageCapture = 0;
                }
                if (!sFogColChanged) {
                    sFogColor[0] = (((w1 >> 24) & 0xFF) / 255.0f);
                    sFogColor[1] = (((w1 >> 16) & 0xFF) / 255.0f);
                    sFogColor[2] = (((w1 >>  8) & 0xFF) / 255.0f);
                    sFogColor[3] = (w1 & 0xFF) / 255.0f;
                    pvr_fog_register_update();
                    sFogColChanged = 1;
                    sPvrColDirty = 1;
                    sPvrTexDirty = 1;
                    sPvrNeedHeader = 1;
                }
                break;
            case G_SETCOMBINE:
                TIMED(sWalkCombineNs, handle_setcombine(w0, w1));
                if (!sCombSame) TIMED(sWalkCombineNs, cc_update_state());
                break;
            case G_SETOTHERMODE_L:
                TIMED(sWalkOmodeNs, handle_setothermode_l(w0, w1));
                break;
            case G_SETOTHERMODE_H:
                TIMED(sWalkOmodeNs, handle_setothermode_h(w0, w1));
                break;
            case G_RDPSETOTHERMODE:
                TIMED(sWalkOmodeNs, handle_rdpsetothermode(w0, w1));
                break;
            case G_SETTILE:
                TIMED(sWalkTexNs, handle_settile(w0, w1));
                break;
            case G_LOADTLUT:
                TIMED(sWalkTexNs, handle_loadtlut(w0, w1));
                break;
            case G_BG_1CYC:
            case G_BG_COPY:
                handle_bg(w0, w1);
                break;
            case G_LOADTILE:
                TIMED(sWalkTexNs, handle_loadtile(w0, w1));
                break;
            case G_SETTILESIZE:
                TIMED(sWalkTexNs, handle_settilesize(w0, w1));
                break;
            case G_LOADBLOCK:
                TIMED(sWalkTexNs, handle_loadblock(w0, w1));
                break;
            case G_SETPRIMDEPTH:
                /* tracked for the Lens of Truth depth-mask texrect (0 = nearest) */
                sPrimDepthZ = (w1 >> 16) & 0xFFFF;
                break;
        }

        __builtin_prefetch((void*)&dl[i] + 32);
    }
}
bool profiler_stop();
void profiler_clean_up();
static int check_exit(void) {
    maple_device_t* cont = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    if (cont) {
        cont_state_t* state = (cont_state_t*)maple_dev_status(cont);
        if (state && (state->buttons & CONT_START) && (state->buttons & CONT_Y)) {
//            profiler_stop();
  //          profiler_clean_up();
            return 1;
        }
    }
    return 0;
}

/* Per-scene state at the start of a PVR scene (pc_process_displaylist, motion_blur_split). */
static void dc_scene_lists_reset(void) {
    sPvrFrameBytes = 0;
    s2DDepth = OVERLAY_Z_START;
    sMultiTexVertCount = 0;
    sMultiTexBatchCount = 0;
    sLensBracket = 0;
    sLensMaskSeen = 0;
    sLensVolNeeded = 0;
    sPtVertCount = 0;
    sPtBatchCount = 0;
    sPtBuffering = 0;
    sTrVertCount = 0;
    sTrBatchCount = 0;
    sTrBuffering = 0;
    sMtxCut = sPtCut = sTrCut = 0;
    pvr_list_begin(PVR_LIST_OP_POLY);
    pvr_dr_init(&sDrState);
    sPvrCurrentList = PVR_LIST_OP_POLY;
    sPvrOnTrList = 0;
    sPvrOnPtList = 0;
    sPvrNeedHeader = 1;
    sPvrColDirty = 1;
    sPvrTexDirty = 1;
    sPvrNoDepthColList = -1;
    sPvrScisX1 = 0; sPvrScisY1 = 0;
    sPvrScisX2 = DC_FB_W; sPvrScisY2 = DC_FB_H;
    sScisActive = 0;
    pvr_submit_user_clip(0, 0, DC_FB_W, DC_FB_H);
    sFrameMaxZ = 0.0f;
    sStarBracket = 0;
    sSkyZ = SKY_Z_START;
    pvr_set_zclip(0);

}

/* Flush the deferred lists (TR, multitexture pass 2, PT, lens volume) before pvr_scene_finish. */

static void dc_scene_submit_lists(void) {
    flush_triangles();
    sPtBuffering = 0;  /* stop buffering before list finalization */
    sTrBuffering = 0;
#ifdef DC_BOOT_TRACE
    if ((sDbgFrameNo % 60) == 0) {
        printf("FOGREG f%u reg %08X fogcol %.2f %.2f %.2f vismono %08X pbz %d dim %d\n", (unsigned)sDbgFrameNo,
               (unsigned)PVR_GET(0x0B4), (double)sFogColor[0], (double)sFogColor[1], (double)sFogColor[2],
               (unsigned)sVisMonoCur, sPauseBackdropZ, sPauseBackdropDim);
        printf("BUFTRACE f%u pt %d/%d verts %d/%d batches  tr %d/%d verts %d/%d batches  onTr %d\n",
               (unsigned)sDbgFrameNo, sPtVertCount, MAX_PT_VERTS, sPtBatchCount, MAX_PT_BATCHES, sTrVertCount,
               MAX_TR_VERTS, sTrBatchCount, MAX_TR_BATCHES, sPvrOnTrList);
    }
#endif

    if (sPvrOnTrList) {
        /* Overflow-fallback path: a one-way switch happened this frame. */
        flush_multitex_pass2();
        flush_deferred_tr();
        pvr_list_finish();
    } else {
        pvr_list_finish();                       /* finish OP (still open all frame) */
        pvr_list_begin(PVR_LIST_TR_POLY);
        flush_multitex_pass2();                  /* pass 2 (skybox/detail) first */
        flush_deferred_tr();                     /* then deferred blended geometry */
        pvr_list_finish();
    }

    /* PT list: flush buffered alpha-test-only geometry */
    pvr_list_begin(PVR_LIST_PT_POLY);
    if (sPtVertCount > 0) {
        pvr_dr_init(&sDrState);
        pvr_submit_user_clip(0, 0, DC_FB_W, DC_FB_H);
        flush_pt_buffer();
    }
#ifdef DC_PROFILE
    /* last in the punch-through list: the pause menu's alpha-tested digits and the HUD
       hearts are PT polys, which draw over translucent ones */
    prof_overlay_draw();
#endif
    pvr_list_finish();

    /* Lens of Truth: circle modifier volume. Affects only the modifier-flagged
       (bracketed lens-actor) TR geometry. Two screen-parallel triangle-fan caps
       over the circle; the prism side walls are degenerate in screen space and
       contribute no spans. */
    if (sLensVolNeeded) {
        #define LENS_VOL_SEGS 24
        static pvr_mod_hdr_t __attribute__((aligned(32))) mh_other, mh_last;
        static pvr_modifier_vol_t __attribute__((aligned(32))) mtri;
        /* Circle volume as a STRIP triangulation of the 24-gon: the classic
           strip vertex order 0, 1, N-1, 2, N-2, ... taken as consecutive
           triples. The fan (all triangles sharing one anchor) only ever
           registered a wedge of the circle on HW; whether that was triangle
           order or per-tile modifier-bin pressure is unproven -- the strip
           changes both. Every triangle carries its own header (KOS-example
           pattern); the last closes the inclusion volume. */
        float px[LENS_VOL_SEGS], py[LENS_VOL_SEGS];
        int seq[LENS_VOL_SEGS];
        {
            const float c = 0.9659258f, sn = 0.2588190f;   /* cos/sin(2*pi/24) */
            float dx = 1.0f, dy = 0.0f;
            for (int i = 0; i < LENS_VOL_SEGS; i++) {
                px[i] = sLensCx + sLensRx * dx;
                py[i] = sLensCy + sLensRy * dy;
                float ndx = dx * c - dy * sn;
                dy = dx * sn + dy * c;
                dx = ndx;
            }
            int lo = 0, hi = LENS_VOL_SEGS;
            for (int i = 0; i < LENS_VOL_SEGS; i++)
                seq[i] = (i & 1) ? --hi : lo++;
            /* seq = 0, 23, 1, 22, 2, ... : consecutive triples tile the polygon */
        }
        pvr_list_begin(PVR_LIST_TR_MOD);
        pvr_dr_init(&sDrState);
        pvr_mod_compile(&mh_other, PVR_LIST_TR_MOD, PVR_MODIFIER_OTHER_POLY, PVR_CULLING_NONE);
        pvr_mod_compile(&mh_last, PVR_LIST_TR_MOD, PVR_MODIFIER_INCLUDE_LAST_POLY, PVR_CULLING_NONE);
        mtri.flags = PVR_CMD_VERTEX_EOL;
        mtri.d1 = mtri.d2 = mtri.d3 = mtri.d4 = mtri.d5 = mtri.d6 = 0;
        for (int t = 0; t < LENS_VOL_SEGS - 2; t++) {
            /* HW finding (fan + strip builds): only the triangle paired with
               the INCLUDE_LAST_POLY header ever registers -- plain OTHER_POLY
               triangles are inert. So close every triangle as its own
               one-triangle volume; the strip triangles do not overlap, so the
               union of the volumes is the polygon. */
            pvr_mod_hdr_t* mh = &mh_last;
            SHZ_PREFETCH(mh);
            shz_sq_memcpy32_1(pvr_dr_target(sDrState), mh);
            mtri.ax = px[seq[t]];     mtri.ay = py[seq[t]];     mtri.az = 8.0e8f;
            mtri.bx = px[seq[t + 1]]; mtri.by = py[seq[t + 1]]; mtri.bz = 8.0e8f;
            mtri.cx = px[seq[t + 2]]; mtri.cy = py[seq[t + 2]]; mtri.cz = 8.0e8f;
            uint32_t *w = (uint32_t *)pvr_dr_target(sDrState);
            memcpy(w, &mtri, 32); pvr_dr_commit(w);
            w = (uint32_t *)pvr_dr_target(sDrState);
            memcpy(w, ((const u8*)&mtri) + 32, 32); pvr_dr_commit(w);
        }
                pvr_list_finish();
    }

}

/* 'MBLR' (see sMbTex): end the blur frame's first scene, rendered into sMbTex[sMbCur], with the
   previous result laid over the world at the blur alpha; then start the scene that goes to the
   screen with that texture as its background. The rest of the list (the HUD) draws over it. */
/* For the pause-screen debug block (z_play.c, -DDC_DEBUG_INFO). */
void DcRender_DebugStats(u32* texEntries, u32* prodBakes, u32* vramFreeK, int* blur) {
    *texEntries = (u32)sTextureCache.pool_pos;
    *prodBakes = gDcProdBakes;
    *vramFreeK = (u32)(pvr_mem_available() / 1024);
    *blur = sMbThisFrame;
}

static void motion_blur_split(void) {
    pvr_poly_cxt_t cxt;
    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
    const float u1 = (float)DC_FB_W / MBLUR_TEX_W, v1 = (float)DC_FB_H / MBLUR_TEX_H;

    if (!sMbThisFrame || sMbSplitDone) return;
    sMbSplitDone = 1;
    flush_triangles();
    if (sMbPrevValid && sMbAlpha > 0) {
        /* over everything drawn so far (the next 2D depth), blended at the blur alpha and point
           sampled, as the N64 draws it (G_RM_CLD_SURF, G_TF_POINT) */
        pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, MBLUR_TEX_W,
                         MBLUR_TEX_H, sMbTex[sMbCur ^ 1], PVR_FILTER_NONE);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.gen.clip_mode = PVR_USERCLIP_DISABLE;
        cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
        cxt.blend.src = PVR_BLEND_SRCALPHA;
        cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
        cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
        pvr_poly_compile(&hdr, &cxt);
        s2DDepth += OVERLAY_Z_STEP;
        {
            const u32 argb = ((u32)(sMbAlpha > 255 ? 255 : sMbAlpha) << 24) | 0x00FFFFFFu;

            if (!sPvrOnTrList) {
                tr_defer_quad_2d(&hdr, 0.0f, 0.0f, (float)DC_FB_W, (float)DC_FB_H, s2DDepth * 1e6f, 0.0f, 0.0f, u1,
                                 v1, argb);
            } else {
                shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
                pvr_submit_quad_tex(0.0f, 0.0f, (float)DC_FB_W, (float)DC_FB_H, s2DDepth * 1e6f, 0.0f, 0.0f, u1,
                                    v1, argb, 0);
            }
        }
        sPvrNeedHeader = 1;
    }
    dc_scene_submit_lists();
    pvr_scene_finish();

    pvr_scene_begin();
    dc_scene_lists_reset();
    pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, MBLUR_TEX_W, MBLUR_TEX_H,
                     sMbTex[sMbCur], PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.clip_mode = PVR_USERCLIP_DISABLE;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.txr.env = PVR_TXRENV_MODULATE;
    pvr_poly_compile(&hdr, &cxt);
    shz_sq_memcpy32_1(pvr_dr_target(sDrState), &hdr);
    sPvrFrameBytes += 32;
    pvr_submit_quad_tex(0.0f, 0.0f, (float)DC_FB_W, (float)DC_FB_H, 1.0e-6f, 0.0f, 0.0f, u1, v1, 0xFFFFFFFFu, 0);
    sPvrNeedHeader = 1;
    sPvrColDirty = 1;
    sPvrTexDirty = 1;
}

#ifdef DC_DEBUG_INFO
#include <dc/perfctr.h>
/* SH4 performance counter 1 (KOS keeps counter 0 for its timer) over the renderer (DL walk +
   list submit), one event per 30 unpaused frames in turn. On hardware the renderer took 48 ms
   a frame in South Clock Town where Flycast says 28, and a cache-timing Flycast build
   (Flycast's own STRICT_MODE models, made tag-only) only added 1.4 ms: these say where the
   rest goes. gDcHwc[k]: per-frame average of event k over its last group, CPU cycles for
   the pipeline freezes (I-cache miss, D-cache miss, FPU, register, branch), a count for
   instructions issued. Shown on the pause screen's debug block (z_play.c). Flycast has no
   performance counters: there it reads 0. */
static const perf_cntr_event_t sHwcEv[DC_HWC_N] = {
    PMCR_PIPELINE_FREEZE_BY_ICACHE_MISS_MODE, PMCR_PIPELINE_FREEZE_BY_DCACHE_MISS_MODE,
    PMCR_PIPELINE_FREEZE_BY_FPU_MODE,         PMCR_PIPELINE_FREEZE_BY_CPU_REGISTER_MODE,
    PMCR_PIPELINE_FREEZE_BY_BRANCH_MODE,      PMCR_INSTRUCTION_ISSUED_MODE,
};
u32 gDcHwc[DC_HWC_N];
static u32 sHwcGroup, sHwcFrames;
static u8 sHwcOn;
static void hwc_begin(void) {
    extern volatile int gDcProfPaused;

    sHwcOn = !gDcProfPaused;
    if (!sHwcOn) return;
    if (sHwcFrames == 0) {
        perf_cntr_stop(PRFC1);
        perf_cntr_clear(PRFC1);
        perf_cntr_start(PRFC1, sHwcEv[sHwcGroup], PMCR_COUNT_CPU_CYCLES);
    } else {
        perf_cntr_resume(PRFC1);
    }
}
static void hwc_end(void) {
    if (!sHwcOn) return;
    perf_cntr_stop(PRFC1);
    if (++sHwcFrames >= 30) {
        gDcHwc[sHwcGroup] = (u32)(perf_cntr_count(PRFC1) / 30);
        sHwcFrames = 0;
        sHwcGroup = (sHwcGroup + 1) % DC_HWC_N;
    }
}
#else
#define hwc_begin() ((void)0)
#define hwc_end() ((void)0)
#endif

void pc_process_displaylist(Gfx* dl) {
#ifdef DC_PERF_HUD
    extern void DcPerfHud_FrameBoundary(void);
    DcPerfHud_FrameBoundary();
#ifdef DC_HEAP_LOW
    {
        /* test: lowest free RAM seen (printed with the HEAP line), for sizing RAM caches */
        extern void* sbrk(intptr_t);
        extern u32 gDcHeapLowKB;
        struct mallinfo mi = mallinfo();
        u32 kb = (u32)((0x8D000000u - 0x10000u - (uintptr_t)sbrk(0) + mi.fordblks) / 1024);

        if (kb < gDcHeapLowKB) gDcHeapLowKB = kb;
    }
#endif
#endif
    if (check_exit()) {
        printf("Exiting...\n");
        exit(0);
    }

    uint64_t frameStart = timer_ns_gettime64();
    sTriSetupOk = sInvisOk = 0;
#ifdef DC_WIPE_TRACE
    if (sWipeTrace > 0) { sWipeTrace--; printf("WIPE: frame start\n"); }
#endif

    if (pvrOOM) {
        pvrOOM = 0;
        printf("TEXWIPE: pvrOOM end-of-frame\n");
        flush_texture_cache_external();
#ifdef DC_WIPE_TRACE
        printf("TEXWIPE: done\n");
        sWipeTrace = 8;
#endif
    }

    /* VisMono toggle/fade: rebake everything through the transform. Naive:
       a ramping alpha (sepia cmd) re-wipes every frame -- revisit if slow. */
    if (sVisMonoWant != sVisMonoFrame) {
        static u32 sVisMonoLog = 0;
        sVisMonoFrame = sVisMonoCur = sVisMonoWant;
        flush_texture_cache_external();
        if (sBgCachedTexID) { pvr_mem_free(sBgCachedTexID); sBgCachedTexID = 0; }
        sEmitCacheDirty = 1;
        sCombCacheDirty = 1;
    sCcVer++;
        sPvrTexDirty = 1;
        sPvrColDirty = 1;
        if (sVisMonoLog < 12) {
            sVisMonoLog++;
            printf("VISMONO: %08lx\n", (unsigned long)sVisMonoCur);
        }
    } else if (sVisMonoCur != sVisMonoFrame) {
        /* back on after last frame's 'VMOF' */
        sVisMonoCur = sVisMonoFrame;
        sEmitCacheDirty = 1;
        sCombCacheDirty = 1;
        sCcVer++;
        sPvrTexDirty = 1;
        sPvrColDirty = 1;
    }

 //   int count = sVblCounter;
///    while (sVblCounter - count < 3) {
   //     thd_pass();
    //}
    sPauseCapThisFrame = 0;
    if (gDcPauseCaptureReq) {
        gDcPauseCaptureReq = 0;
        if (sPauseCapTex == NULL) {
            sPauseCapTex = pvr_mem_malloc(PAUSECAP_TEX_W * PAUSECAP_TEX_H * 2);
        }
        if (sPauseCapTex == NULL) {
            bake_reclaim_idle(NULL); /* idle bakes first, as for the motion blur */
            sPauseCapTex = pvr_mem_malloc(PAUSECAP_TEX_W * PAUSECAP_TEX_H * 2);
        }
        if (sPauseCapTex == NULL) {
            flush_texture_cache(); /* VRAM full of cached textures: make room */
            sPauseCapTex = pvr_mem_malloc(PAUSECAP_TEX_W * PAUSECAP_TEX_H * 2);
        }
    }
    {
        const int want = gDcMotionBlurAlpha;

        gDcMotionBlurAlpha = -1;
        sMbThisFrame = sMbSplitDone = 0;
        if (DC_MOTION_BLUR && want >= 0 && sPauseCapTex == NULL) {
            for (int k = 0; k < 2; k++) {
                if (sMbTex[k] == NULL) sMbTex[k] = pvr_mem_malloc(MBLUR_TEX_W * MBLUR_TEX_H * 2);
                if (sMbTex[k] == NULL) {
                    /* 1 MB each: first free idle bakes (the moss walls' large ones hold up to
                       2 MB), and wipe the texture cache only if that is not enough; the opening
                       intro wiped it at the moon shots on every loop */
                    const u32 freed = bake_reclaim_idle(NULL);

                    sMbTex[k] = pvr_mem_malloc(MBLUR_TEX_W * MBLUR_TEX_H * 2);
                    if (sOomLogged < 64) { sOomLogged++; printf("PVROOM: motion blur %d: freed %u B of idle bakes, %s\n", k, (unsigned)freed, sMbTex[k] ? "ok" : "wiping textures"); }
                }
                if (sMbTex[k] == NULL) {
                    flush_texture_cache(); /* VRAM full of cached textures: make room */
                    sMbTex[k] = pvr_mem_malloc(MBLUR_TEX_W * MBLUR_TEX_H * 2);
                }
            }
            if (sMbTex[0] != NULL && sMbTex[1] != NULL) {
                sMbThisFrame = 1;
                sMbAlpha = want;
            }
        }
        if (!sMbThisFrame && (sMbTex[0] != NULL || sMbTex[1] != NULL)) {
            /* blur ended: give the 2 MB of VRAM back */
            pvr_wait_ready();
            for (int k = 0; k < 2; k++) {
                if (sMbTex[k] != NULL) pvr_mem_free(sMbTex[k]);
                sMbTex[k] = NULL;
            }
            sMbPrevValid = 0;
        }
    }
    if (sPauseCapTex != NULL && !sPauseCapValid) {
        /* render this frame into the backdrop texture (it isn't shown on screen) */
        pvr_scene_begin_rtt(sPauseCapTex, DC_FB_W, DC_FB_H, PAUSECAP_TEX_W);
        sPauseCapThisFrame = 1;
    } else if (sMbThisFrame) {
        pvr_scene_begin_rtt(sMbTex[sMbCur], DC_FB_W, DC_FB_H, MBLUR_TEX_W); /* shown by motion_blur_split */
    } else {
        pvr_scene_begin();
    }
    sPauseCapUsed = 0;
    dc_scene_lists_reset();

    rsp_reset();

    hwc_begin();
    uint64_t _tWalk0 = timer_ns_gettime64();
    walk_dl(dl, 0);
    uint64_t _tWalk1 = timer_ns_gettime64();
    sFrameWalkNs += _tWalk1 - _tWalk0;
    if (sMbThisFrame && !sMbSplitDone) motion_blur_split(); /* no marker came: show the frame anyway */
    dc_scene_submit_lists();
    hwc_end();

    uint64_t _tFlush1 = timer_ns_gettime64();
    sFrameFlushNs += _tFlush1 - _tWalk1;   /* list-finalize + TR/PT flushes (CPU submit) */
#ifdef DC_CMD_STATS
    {
        extern u32 gDcCmdN[256], gDcCmdSame[256];
        static u32 sCsFrames;
        if (++sCsFrames == 300) {
            char line[512];
            int len = 0;
            for (int c = 0; c < 256; c++) {
                if (gDcCmdN[c] >= 300 && len < 480)
                    len += snprintf(line + len, sizeof(line) - len, " %02X:%u/%u", c, (unsigned)(gDcCmdN[c] / 300),
                                    (unsigned)(gDcCmdSame[c] / 300));
                gDcCmdN[c] = gDcCmdSame[c] = 0;
            }
            line[len] = 0;
            printf("CMDSTATS per frame op:count/repeats%s\n", line);
            sCsFrames = 0;
        }
    }
#endif
#ifdef DC_EMIT_STATS
    {
        static u32 sEsFrames;
        if (++sEsFrames == 300) {
            printf("EMITSTATS per frame: fast %u twotex %u pt %u tr %u zconst %u decal %u other %u | headers %u texhdr rebuilds %u evc_fill %u\n",
                   (unsigned)(gDcEs[0] / 300), (unsigned)(gDcEs[1] / 300), (unsigned)(gDcEs[2] / 300), (unsigned)(gDcEs[4] / 300),
                   (unsigned)(gDcEs[8] / 300), (unsigned)(gDcEs[16] / 300),
                   (unsigned)((gDcEs[3] + gDcEs[5] + gDcEs[6] + gDcEs[7] + gDcEs[9] + gDcEs[10] + gDcEs[12] + gDcEs[17] + gDcEs[18] + gDcEs[20]) / 300),
                   (unsigned)(gDcEsHdr / 300), (unsigned)(gDcEsRebuild / 300), (unsigned)(gDcEsEvc / 300));
            printf("EMITPAIRS per frame: TRI2 %u, both fast-emitted %u, of those sharing an edge %u\n",
                   (unsigned)(gDcEsPairs / 300), (unsigned)(gDcEsPairsFast / 300), (unsigned)(gDcEsPairsQuad / 300));
            {
                extern u32 gDcEsResolve, gDcEsResolveSame;
                printf("EMITRESOLVE per frame: render-tile resolves %u, same texture as bound %u\n",
                       (unsigned)(gDcEsResolve / 300), (unsigned)(gDcEsResolveSame / 300));
                gDcEsResolve = gDcEsResolveSame = 0;
            }
            gDcEsPairs = gDcEsPairsFast = gDcEsPairsQuad = 0;
            for (int k = 0; k < 32; k++) gDcEs[k] = 0;
            gDcEsHdr = gDcEsRebuild = gDcEsEvc = 0;
            sEsFrames = 0;
        }
    }
#endif
#ifdef DC_RUN_STATS
    DcRunStats_Report();
#endif
#if DC_AUTOCULL
#ifdef DC_HORSE_LOG
    if (sHorseDls) printf("HCULL dls%u skipped%u learning%u never%u srcmiss%u clr%u\n", (unsigned)sHorseDls, (unsigned)sHorseSkipped,
                          (unsigned)sHorseLearning, (unsigned)sHorseNever, (unsigned)sHorseSrcMiss, (unsigned)sDlCullClearFrame);
    sHorseDls = sHorseSkipped = sHorseLearning = sHorseNever = sHorseSrcMiss = 0;
    gDcHorseBracket = 0;
#endif
    sDlCur = NULL;
    sDlSkipGeo = 0;
    if (++sDlCullClearFrame >= 600) {
        sDlCullClearFrame = 0;
        memset(sDlCull, 0, sizeof(sDlCull));
        memset(sSlotTag, 0, sizeof(sSlotTag));
    }
#endif
#ifdef DC_PROFILE
    {
        static u32 sTcFrames;
        if (++sTcFrames == 300) {
            printf("TRICULL per frame: in %u  off-screen %u (room %u)  behind %u  back-facing %u  drawn %u  clipped %u\n",
                   (unsigned)(sTriCull.in / 300), (unsigned)(sTriCull.off / 300), (unsigned)(sTriCull.offroom / 300),
                   (unsigned)(sTriCull.behind / 300),
                   (unsigned)(sTriCull.back / 300), (unsigned)(sTriCull.drawn / 300), (unsigned)(sTriCull.clipped / 300));
            printf("TRICULL DLs with triangles %u/frame; wholly off-screen %u DLs holding %u tris/frame\n",
                   (unsigned)(sTriCull.dls / 300), (unsigned)(sTriCull.wholeOffDls / 300),
                   (unsigned)(sTriCull.wholeOffTris / 300));
#if DC_AUTOCULL
            printf("INVIS %u triangles, %u rectangles per frame dropped (blended, alpha 0)\n",
                   (unsigned)(sInvisTris / 300), (unsigned)(sInvisRects / 300));
            sInvisTris = sInvisRects = 0;
            printf("AUTOCULL skipped %u DLs, %u vertices per frame\n", (unsigned)(sDlCullSkipped / 300),
                   (unsigned)(sDlCullSkippedVtx / 300));
            printf("OFFWHY tris(dls)/frame: noentry %u(%u) share %u(%u) mtx %u(%u) popmtx %u(%u) dl %u(%u) branchz %u(%u) learning %u(%u) boxvis %u(%u)\n",
                   sOffWhyTris[0] / 300, sOffWhyDls[0] / 300, sOffWhyTris[1] / 300, sOffWhyDls[1] / 300,
                   sOffWhyTris[2] / 300, sOffWhyDls[2] / 300, sOffWhyTris[3] / 300, sOffWhyDls[3] / 300,
                   sOffWhyTris[4] / 300, sOffWhyDls[4] / 300, sOffWhyTris[5] / 300, sOffWhyDls[5] / 300,
                   sOffWhyTris[6] / 300, sOffWhyDls[6] / 300, sOffWhyTris[7] / 300, sOffWhyDls[7] / 300);
            memset(sOffWhyTris, 0, sizeof(sOffWhyTris));
            memset(sOffWhyDls, 0, sizeof(sOffWhyDls));
            sDlCullSkipped = sDlCullSkippedVtx = 0;
#endif
            sTcFrames = 0;
            memset(&sTriCull, 0, sizeof(sTriCull));
        }
    }
#endif
    PresentHold();
    pvr_scene_finish();
#ifdef DC_FLIP_LOG
    flip_log_report();
#endif
    if (sMbThisFrame && !gDcMotionBlurNoSave) {
        sMbCur ^= 1;
        sMbPrevValid = 1;
    }
    if (sPauseCapThisFrame) {
        sPauseCapValid = 1; /* the texture now holds the captured frame */
    } else if (sPauseCapValid && !sPauseCapUsed) {
        /* menu closed: give the 1 MB of VRAM back */
        pvr_wait_ready();
        pvr_mem_free(sPauseCapTex);
        sPauseCapTex = NULL;
        sPauseCapValid = 0;
    }
    uint64_t _tFin1 = timer_ns_gettime64();
    sFrameFinishNs += _tFin1 - _tFlush1 - sPresentHoldNs;   /* GPU wait */
    sFrameCount++;
#ifdef DC_ZERO_TRACE
    {
        extern u32 gDcZeroTris, gDcZeroDl;
        if ((sFrameCount % 100) == 0) {
            printf("ZEROTRIS f%u %u per 100 frames, last list %08X\n", (unsigned)sFrameCount, (unsigned)gDcZeroTris,
                   (unsigned)gDcZeroDl);
            gDcZeroTris = 0;
        }
    }
#endif
#ifdef DC_DIAG
    DcDiag_FrameTick();
#ifdef DC_DIAG_TEST_CRASH
    if (sFrameCount == 200) {
        /* Check of the report screen. Flycast does not trap unaligned reads (real hardware
           does), so DC_DIAG_TEST_CRASH=2 uses a failed assert, which draws the same report. */
        if (DC_DIAG_TEST_CRASH == 2) {
            DcDiag_Fail("DC_DIAG_TEST_CRASH=2"); /* NDEBUG builds compile assert() out */
        } else {
            volatile u8 buf[8] = { 0 };
            volatile u32 v = *(volatile u32*)(buf + 1);
            (void)v;
        }
    }
#endif
#endif

    /*  FPS report every 10s */
    uint64_t frameEnd = timer_ns_gettime64();
    uint64_t frameTime = frameEnd - frameStart;
    sPA_Total += frameTime;
    if (frameTime < sPA_FrameMin) sPA_FrameMin = frameTime;
    if (frameTime > sPA_FrameMax) sPA_FrameMax = frameTime;
    sPC_Frames++;
    sDbgFrameNo++;
#ifdef DC_HITCH_LOG
    {
        /* One line per long frame (frame-to-frame period >= DC_HITCH_MS), with where the
           time went: game logic, the pre-update (background pump, input, audio), the DL walk,
           list flush, GPU wait, texture uploads, and disc reads made on the game thread. */
#ifndef DC_HITCH_MS
#define DC_HITCH_MS 70
#endif
        extern u32 gDcTraceUpdateUs, gDcHitchPreUs;
        extern u32 gDcHitchDmaUs, gDcHitchDmaCalls, gDcHitchDmaBytes, gDcHitchSlowUs;
        extern const char* gDcHitchSlowName;
        static uint64_t sHitchLastEnd;
        static u32 sHitchMiss, sHitchTexels, sHitchFrames;
        /* Displayed frame period: frames are paced by WaitForVBlank, so the time from one
           wait's end to the next is what the player sees (end-of-work to end-of-work swings
           with how much work each frame did even when every frame shows on time). Here the
           next wait hasn't happened yet, so use the work done since the last wait plus the
           vblank budget it can't exceed: periodMs = time since the last wait ended, rounded
           up to whole vblanks with a 3-vblank (50 ms) floor. */
        extern uint64_t gDcHitchWaitEnd;
        u32 sinceWaitMs = gDcHitchWaitEnd ? (u32)((frameEnd - gDcHitchWaitEnd) / 1000000) : 0;
        u32 periodMs = (sinceWaitMs <= 47) ? 50 : (u32)(((sinceWaitMs + 16) / 16.6667f)) * 16 + 17;
        (void)sHitchLastEnd;

        /* Histogram of real displayed periods in vblanks (wait end to wait end); a 4-vblank
           frame (67 ms) is a visible stutter at 20 fps but falls under DC_HITCH_MS. */
        {
            /* gDcHitchWaitEnd is the end of the wait before THIS frame; the period it closes
               belongs to the previous frame, so print that frame's breakdown (kept in sPrev). */
            extern u32 gDcTraceUpdateUs, gDcHitchPreUs;
            extern uint64_t gDcHitchWaitNs;
            extern volatile u32 gDcHitchAudioUs;
            static uint64_t sPrevWaitEnd;
            static u32 sHist[8], sHistN;
            static u32 sPrev[8];
            if (gDcHitchWaitEnd != 0 && gDcHitchWaitEnd != sPrevWaitEnd) {
                if (sPrevWaitEnd != 0) {
                    u32 vb = (u32)(((gDcHitchWaitEnd - sPrevWaitEnd) + 8333333ull) / 16683333ull);
                    sHist[vb > 7 ? 7 : vb]++;
                    if (vb == 4 || vb == 5) {
                        extern volatile u32 gDcVblMaxGapUs;
                        extern u32 gDcHitchVblDelta;
                        HITCH_PRINTF("SLIP f%u %u vblanks: work %u (update %u pre %u walk %u flush %u gpu %u) ms, wait %u ms, "
                               "audio %u ms, tex %u; vbl count +%u, max vbl gap %u us\n",
                               (unsigned)sHitchFrames - 1, (unsigned)vb, (unsigned)sPrev[0], (unsigned)sPrev[1],
                               (unsigned)sPrev[2], (unsigned)sPrev[3], (unsigned)sPrev[4], (unsigned)sPrev[5],
                               (unsigned)(gDcHitchWaitNs / 1000000), (unsigned)sPrev[6], (unsigned)sPrev[7],
                               (unsigned)gDcHitchVblDelta, (unsigned)gDcVblMaxGapUs);
                    }
                    {
                        /* wake latency after the vblank that ended each of the last frames' waits */
                        extern u32 gDcWakeLateUs, gDcWakeEntryVbl, gDcWakeLoops;
                        static u32 sLateLog[6];
                        static u32 sLateN;
                        sLateLog[sLateN++ % 6] = gDcWakeLateUs / 100 | gDcWakeEntryVbl << 20 | gDcWakeLoops << 24;
                        if (vb == 4 || vb == 5) {
                            HITCH_PRINTF("  wakes (late x0.1ms / vbl at entry / loops), oldest first:");
                            for (u32 k = 0; k < 6; k++) {
                                u32 x = sLateLog[(sLateN + k) % 6];
                                HITCH_PRINTF(" %u/%u/%u", (unsigned)(x & 0xFFFFF), (unsigned)((x >> 20) & 0xF),
                                       (unsigned)(x >> 24));
                            }
                            HITCH_PRINTF("\n");
                        }
                    }
                    {
                        extern volatile u32 gDcVblMaxGapUs;
                        gDcVblMaxGapUs = 0;
                    }
                }
                sPrevWaitEnd = gDcHitchWaitEnd;
                if (++sHistN == 200) {
                    HITCH_PRINTF("PERIODS (vblanks 1..7+): %u %u %u %u %u %u %u\n", (unsigned)sHist[1], (unsigned)sHist[2],
                           (unsigned)sHist[3], (unsigned)sHist[4], (unsigned)sHist[5], (unsigned)sHist[6],
                           (unsigned)sHist[7]);
                    memset(sHist, 0, sizeof(sHist));
                    sHistN = 0;
                }
            }
            sPrev[0] = sinceWaitMs;
            sPrev[1] = gDcTraceUpdateUs / 1000;
            sPrev[2] = gDcHitchPreUs / 1000;
            sPrev[3] = (u32)((_tWalk1 - _tWalk0) / 1000000);
            sPrev[4] = (u32)((_tFlush1 - _tWalk1) / 1000000);
            sPrev[5] = (u32)((_tFin1 - _tFlush1) / 1000000);
            sPrev[6] = gDcHitchAudioUs / 1000;
            sPrev[7] = sDbgTexMiss - sHitchMiss;
        }

        sHitchFrames++;
        if (periodMs >= DC_HITCH_MS) {
            extern uint64_t gDcHitchWaitNs, gDcHitchWaitEnd;
            HITCH_PRINTF("  prev vblank wait %u ms; wait end -> DL start %u ms; DL start -> end %u ms\n",
                   (unsigned)(gDcHitchWaitNs / 1000000), (unsigned)((frameStart - gDcHitchWaitEnd) / 1000000),
                   (unsigned)((frameEnd - frameStart) / 1000000));
            HITCH_PRINTF("HITCH f%u %ums: update %u pre %u walk %u flush %u gpu %u ms | tex %u (%uK texels) | disc %u ms %u reads %uKB, slowest %s %u ms\n",
                   (unsigned)sHitchFrames, (unsigned)periodMs, (unsigned)(gDcTraceUpdateUs / 1000),
                   (unsigned)(gDcHitchPreUs / 1000), (unsigned)((_tWalk1 - _tWalk0) / 1000000),
                   (unsigned)((_tFlush1 - _tWalk1) / 1000000), (unsigned)((_tFin1 - _tFlush1) / 1000000),
                   (unsigned)(sDbgTexMiss - sHitchMiss), (unsigned)((sDbgTexMissTexels - sHitchTexels) / 1024),
                   (unsigned)(gDcHitchDmaUs / 1000), (unsigned)gDcHitchDmaCalls, (unsigned)(gDcHitchDmaBytes / 1024),
                   gDcHitchSlowName, (unsigned)(gDcHitchSlowUs / 1000));
            if (periodMs >= 500) {
                struct mallinfo mi = mallinfo();
                extern void* sbrk(intptr_t);
                u32 top = (u32)(uintptr_t)sbrk(0);
                HITCH_PRINTF("  RAM: malloc arena %u KB, in use %u KB, free in arena %u KB; heap top %08X, %u KB to end of RAM\n",
                       (unsigned)(mi.arena / 1024), (unsigned)(mi.uordblks / 1024), (unsigned)(mi.fordblks / 1024),
                       (unsigned)top, (unsigned)((0x8D000000u - top) / 1024));
            }
            {
                extern volatile u32 gDcHitchAudioUs, gDcHitchAudioMaxUs, gDcHitchAudioDiscUs, gDcHitchAudioDiscN;
                HITCH_PRINTF("  audio thread %u ms (max update %u ms), audio disc %u ms in %u reads\n",
                       (unsigned)(gDcHitchAudioUs / 1000), (unsigned)(gDcHitchAudioMaxUs / 1000),
                       (unsigned)(gDcHitchAudioDiscUs / 1000), (unsigned)gDcHitchAudioDiscN);
            }
        }
#if defined(DC_PROFILE) || defined(DC_DEBUG_INFO)
        {
            extern volatile u32 gDcHitchAudioUs;
            extern u32 gDcHitchVblDelta;
            extern int gDcUpdateRate;
            DcProfFrame pf;

            pf.workUs = gDcHitchWaitEnd ? (u32)((frameEnd - gDcHitchWaitEnd - sPresentHoldNs) / 1000) : 0;
            pf.updateUs = gDcTraceUpdateUs;
            {
                extern u32 gDcProfDrawUs;

                pf.drawUs = gDcProfDrawUs;
#ifdef DC_PROFILE
                pf.roomUs = gDcProfRoomUs;
                pf.roomTris = gDcProfRoomTris;
                pf.roomDirect = gDcProfRoomDirect;
                {
                    static u32 sProfVtx0, sProfDrawn0, sProfEmits0;
                    u32 drawn = sDbgFastEmit + sDbgClipEmit;

                    pf.vtx = sDbgVtxIn - sProfVtx0;
                    pf.drawn = (drawn >= sProfDrawn0) ? drawn - sProfDrawn0 : drawn; /* reset by the perf log */
                    pf.emits = sDbgEmits - sProfEmits0;
                    sProfVtx0 = sDbgVtxIn;
                    sProfDrawn0 = drawn;
                    sProfEmits0 = sDbgEmits;
                }
                {
                    static u32 sWhyFrames;
                    if (++sWhyFrames == 600) {
                        printf("WHYTRIS mtx %u mw %u mm %u clip %u light %u texrect %u pt %u tr %u nonaff %u mtex %u zc %u other %u v2 %u (per frame, 600 frames)\n",
                               gDcProfWhyTris[0] / 600, gDcProfWhyTris[1] / 600, gDcProfWhyTris[2] / 600,
                               gDcProfWhyTris[3] / 600, gDcProfWhyTris[4] / 600, gDcProfWhyTris[5] / 600,
                               gDcProfWhyTris[6] / 600, gDcProfWhyTris[7] / 600, gDcProfWhyTris[8] / 600,
                               gDcProfWhyTris[9] / 600, gDcProfWhyTris[10] / 600, gDcProfWhyTris[11] / 600,
                               gDcProfV2Tris / 600);
                        {
                            char line[256];
                            int len = 0;

                            for (int c = 0; c < 256; c++) {
                                if (sProfRoomCmd[c] >= 600 && len < 230)
                                    len += snprintf(line + len, sizeof(line) - len, " %02X:%u", c, sProfRoomCmd[c] / 600);
                                sProfRoomCmd[c] = 0;
                            }
                            line[len] = 0;
                            printf("ROOMCMD%s (per frame)\n", line);
                        }
                        sWhyFrames = 0;
                        for (int b = 0; b < 12; b++) gDcProfWhyTris[b] = 0;
                        gDcProfV2Tris = 0;
                    }
                }
                gDcProfCandTris = gDcProfCandOkTris = 0;
                pf.roomClip = gDcProfRoomClip;
                gDcProfRoomDirect = gDcProfRoomClip = 0;
                pf.tris = (sDbgTriIn >= sProfTris0) ? sDbgTriIn - sProfTris0 : sDbgTriIn;
                sProfTris0 = sDbgTriIn;
                gDcProfRoomUs = gDcProfRoomTris = 0;
#else
                pf.roomUs = pf.roomTris = pf.tris = pf.roomDirect = pf.roomClip = pf.vtx = pf.drawn = pf.emits = 0;
#endif
                gDcProfDrawUs = 0;
            }
            pf.renderUs = (u32)((_tFlush1 - _tWalk0) / 1000);
            pf.gpuWaitUs = (u32)((_tFin1 - _tFlush1 - sPresentHoldNs) / 1000);
            pf.audioUs = gDcHitchAudioUs;
            pf.discUs = gDcHitchDmaUs;
            pf.texUploads = sDbgTexMiss - sHitchMiss;
            pf.vblanks = gDcHitchVblDelta;
            pf.targetVblanks = (u32)(gDcUpdateRate < 1 ? 1 : gDcUpdateRate > 3 ? 3 : gDcUpdateRate);
            DcProf_Frame(&pf);
        }
#endif
        {
            extern volatile u32 gDcHitchAudioUs, gDcHitchAudioMaxUs, gDcHitchAudioDiscUs, gDcHitchAudioDiscN;
            gDcHitchAudioUs = gDcHitchAudioMaxUs = gDcHitchAudioDiscUs = gDcHitchAudioDiscN = 0;
        }
        {
            extern const char* gDcHitchSegName[24];
            extern u32 gDcHitchSegUs[24], gDcHitchSegBytes[24];
            extern int gDcHitchSegN;
            if (periodMs >= 200) {
                extern u32 gDcHitchDiscCmds;
                extern u32 gDcDiscPackedReads, gDcDiscPackedSaved;
                HITCH_PRINTF("  disc commands %u, packed reads %u saved %u KB\n", (unsigned)gDcHitchDiscCmds,
                             (unsigned)gDcDiscPackedReads, (unsigned)(gDcDiscPackedSaved / 1024));
                gDcDiscPackedReads = gDcDiscPackedSaved = 0;
                for (int k = 0; k < gDcHitchSegN; k++) {
                    if (gDcHitchSegUs[k] >= 10000) {
                        HITCH_PRINTF("  disc %-28s %4u ms %5u KB\n", gDcHitchSegName[k], (unsigned)(gDcHitchSegUs[k] / 1000),
                               (unsigned)(gDcHitchSegBytes[k] / 1024));
                    }
                }
            }
            gDcHitchSegN = 0;
            {
                extern u32 gDcHitchDiscCmds;
                gDcHitchDiscCmds = 0;
            }
        }
        if (periodMs >= DC_HITCH_MS && (sDbgTexMiss - sHitchMiss) >= 10) {
            HITCH_PRINTF("  tex time: convert %u ms, twiddle+load %u ms\n", (unsigned)(gDcTexConvNs / 1000000),
                   (unsigned)(gDcTexLoadNs / 1000000));
        }
        gDcTexConvNs = gDcTexLoadNs = 0;
        if (periodMs >= DC_HITCH_MS && (sDbgTexMiss - sHitchMiss) >= 40) {
            extern u32 gDcHitchMissAddr[8], gDcHitchDmaDst[4];
            HITCH_PRINTF("  misses (addr|fmt<<29|dirty<<28): %08X %08X %08X %08X %08X %08X; dma dst %08X %08X %08X %08X\n",
                   gDcHitchMissAddr[0], gDcHitchMissAddr[1], gDcHitchMissAddr[2], gDcHitchMissAddr[3],
                   gDcHitchMissAddr[4], gDcHitchMissAddr[5], gDcHitchDmaDst[0], gDcHitchDmaDst[1], gDcHitchDmaDst[2],
                   gDcHitchDmaDst[3]);
        }
        {
            extern u32 gDcHitchMissN;
            gDcHitchMissN = 0;
        }
        sHitchLastEnd = frameEnd;
        sHitchMiss = sDbgTexMiss;
        sHitchTexels = sDbgTexMissTexels;
        gDcHitchDmaUs = gDcHitchDmaCalls = gDcHitchDmaBytes = gDcHitchSlowUs = 0;
        gDcHitchSlowName = "";
    }
#endif

    uint32_t now_ms = timer_ms_gettime64();
    if (sProf_ReportTimer == 0) sProf_ReportTimer = now_ms;
    if (now_ms - sProf_ReportTimer >= PROF_REPORT_INTERVAL_MS && sPC_Frames > 0) {
#if WALK_STATS
        /* One-shot: measure timer_ns_gettime64 cost so we can judge how much of
           sPF_Tri is real work vs. the profiler measuring itself (2 reads/triangle). */
        static int sCalibrated = 0;
        if (!sCalibrated) {
            sCalibrated = 1;
            volatile uint64_t sink = 0;
            uint64_t c0 = timer_ns_gettime64();
            for (int k = 0; k < 100000; k++) sink += timer_ns_gettime64();
            uint64_t c1 = timer_ns_gettime64();
            printf("  TIMER CAL: %.1f ns/call  (tri overhead ~= 2*this*in/frame)\n",
                   (double)(c1 - c0) / 100000.0);
        }
#endif
        float elapsed_s = (now_ms - sProf_ReportTimer) / 1000.0f;
        float fps = sPC_Frames / elapsed_s;
        float avgMs = NS_TO_MS(sPA_Total / sPC_Frames);
        float minMs = NS_TO_MS(sPA_FrameMin);
        float maxMs = NS_TO_MS(sPA_FrameMax);
#ifdef DC_AFFINE_TRACE
        printf("AFFINE split %u triangles into +%u\n", (unsigned)sAffRoots, (unsigned)sAffOut);
        sAffRoots = sAffOut = 0;
#endif
        printf("FPS: %.1f  avg %.1fms  min %.1fms  max %.1fms  (%lu frames)\n",
               fps, avgMs, minMs, maxMs, (unsigned long)sPC_Frames);
#ifdef DC_PERF
        { static u32 sLastBakes, sLastRc; static uint64_t sLastNs; extern volatile u32 gDcAudReads, gDcAudBytes, gDcAudUs; printf("AUDREADS %u, %u KB, %u ms\n", (unsigned)gDcAudReads, (unsigned)(gDcAudBytes >> 10), (unsigned)(gDcAudUs / 1000)); gDcAudReads = gDcAudBytes = gDcAudUs = 0; extern u32 gDcProdDecodes, gDcProdDecodeCI; printf("PRODDECODES %u (CI %u)\n", (unsigned)gDcProdDecodes, (unsigned)gDcProdDecodeCI); gDcProdDecodes = gDcProdDecodeCI = 0; printf("PRODBAKES %u %.2fms RECOLORS %u EVC hit %u miss %u\n", (unsigned)(gDcProdBakes - sLastBakes), (double)(gDcProdBakeNs - sLastNs) / 1e6, (unsigned)(gDcRecolorBakes - sLastRc), (unsigned)gDcEvcHit, (unsigned)gDcEvcMiss); gDcEvcHit = gDcEvcMiss = 0; sLastBakes = gDcProdBakes; sLastNs = gDcProdBakeNs; sLastRc = gDcRecolorBakes; }
#endif
#ifdef DC_PERF_HUD
        {
            /* free RAM: unclaimed heap top (stack lives above 0x8D000000 - 64 KB) + free chunks */
            extern void* sbrk(intptr_t);
            struct mallinfo mi = mallinfo();

            printf("HEAP: free %u KB (top %u KB + chunks %u KB)\n",
                   (unsigned)((0x8D000000u - 0x10000u - (uintptr_t)sbrk(0) + mi.fordblks) / 1024),
                   (unsigned)((0x8D000000u - 0x10000u - (uintptr_t)sbrk(0)) / 1024), (unsigned)(mi.fordblks / 1024));
#ifdef DC_HEAP_LOW
            {
                extern u32 gDcHeapLowKB;
                printf("HEAPLOW %u KB\n", (unsigned)gDcHeapLowKB);
            }
#endif
        }
#endif
#if WALK_STATS
        printf("  frame split ms: walk=%.1f (cpu DL) flush=%.1f (cpu submit) gpuwait=%.1f\n",
               NS_TO_MS(sFrameWalkNs / sPC_Frames), NS_TO_MS(sFrameFlushNs / sPC_Frames),
               NS_TO_MS(sFrameFinishNs / sPC_Frames));
        printf("  walk internals ms: combine=%.1f othermode=%.1f tex/tile=%.1f (rest = geom+dispatch)\n",
               NS_TO_MS(sWalkCombineNs / sPC_Frames), NS_TO_MS(sWalkOmodeNs / sPC_Frames),
               NS_TO_MS(sWalkTexNs / sPC_Frames));
        printf("  loadtlut: %lu/frame, %lu redundant (same content) = %lu%%\n",
               (unsigned long)(sTlutCalls / sPC_Frames),
               (unsigned long)(sTlutRedundant / sPC_Frames),
               (unsigned long)(sTlutCalls ? (100 * sTlutRedundant / sTlutCalls) : 0));
        printf("  emit: in=%lu (%lu/frame) fast=%lu clip=%lu emitted=%lu/frame\n",
               (unsigned long)sDbgTriIn, (unsigned long)(sDbgTriIn / sPC_Frames),
               (unsigned long)sDbgFastEmit, (unsigned long)sDbgClipEmit,
               (unsigned long)((sDbgFastEmit + sDbgClipEmit) / sPC_Frames));
#ifdef DC_BOOT_TRACE
        printf("  2d/frame: texrect %lu (%.2f ms) fillrect %lu (%.2f ms) bg %lu (%.2f ms)\n",
               (unsigned long)(sDbg_draw_texrect_n / sPC_Frames), NS_TO_MS(sDbg_draw_texrect_ns / sPC_Frames),
               (unsigned long)(sDbg_handle_fillrect_n / sPC_Frames), NS_TO_MS(sDbg_handle_fillrect_ns / sPC_Frames),
               (unsigned long)(sDbg_handle_bg_n / sPC_Frames), NS_TO_MS(sDbg_handle_bg_ns / sPC_Frames));
        sDbg_draw_texrect_n = sDbg_handle_fillrect_n = sDbg_handle_bg_n = 0;
        sDbg_draw_texrect_ns = sDbg_handle_fillrect_ns = sDbg_handle_bg_ns = 0;
#endif
        printf("  texture misses/frame: %lu (%lu texels)\n", (unsigned long)(sDbgTexMiss / sPC_Frames),
               (unsigned long)(sDbgTexMissTexels / sPC_Frames));
        sDbgTexMiss = sDbgTexMissTexels = 0;
        printf("  polys/frame: OP=%lu TR=%lu PT=%lu total=%lu\n",
               (unsigned long)(sDbgPolyOP / sPC_Frames),
               (unsigned long)(sDbgPolyTR / sPC_Frames),
               (unsigned long)(sDbgPolyPT / sPC_Frames),
               (unsigned long)((sDbgPolyOP + sDbgPolyTR + sDbgPolyPT) / sPC_Frames));
        printf("  cpu ms/frame: tex=%.2f (upload=%.2f) vtx=%.2f tri=%.2f mtx=%.2f comb=%.2f 2d=%.2f\n",
               NS_TO_MS(sPF_Tex / sPC_Frames), NS_TO_MS(sPF_TexUpload / sPC_Frames),
               NS_TO_MS(sPF_Vtx / sPC_Frames), NS_TO_MS(sPF_Tri / sPC_Frames),
               NS_TO_MS(sPF_Mtx / sPC_Frames), NS_TO_MS(sPF_Combiner / sPC_Frames),
               NS_TO_MS(sPF_Draw2D / sPC_Frames));
#endif
        sDbgFastEmit = 0; sDbgClipEmit = 0; sDbgTriIn = 0;
        sDbgPolyOP = 0; sDbgPolyTR = 0; sDbgPolyPT = 0;
        sPF_Tex = sPF_TexUpload = sPF_Vtx = sPF_Tri = 0;
        sPF_Mtx = sPF_Combiner = sPF_Draw2D = 0;
        sPA_Total = 0; sPA_FrameMin = UINT64_MAX; sPA_FrameMax = 0;
        sFrameWalkNs = 0; sFrameFlushNs = 0; sFrameFinishNs = 0;
        sWalkCombineNs = 0; sWalkOmodeNs = 0; sWalkTexNs = 0;
        sTlutCalls = 0; sTlutRedundant = 0;
        sPC_Frames = 0; sProf_ReportTimer = now_ms;
    }

#ifdef DC_HITCH_LOG
    {
        extern uint64_t gDcHitchWaitNs, gDcHitchWaitEnd;
        extern u32 gDcHitchVblDelta;
        u32 before = sLastVbl;
        uint64_t w0 = timer_ns_gettime64();
        WaitForVBlank();
        gDcHitchWaitEnd = timer_ns_gettime64();
        gDcHitchWaitNs = gDcHitchWaitEnd - w0;
        gDcHitchVblDelta = sLastVbl - before;
    }
#else
    WaitForVBlank();
#endif
}
#ifdef DC_HITCH_LOG
uint64_t gDcHitchWaitNs, gDcHitchWaitEnd;
u32 gDcHitchVblDelta;
#endif

#ifdef DC_BOOT_TRACE
/* Hang finder: when no frame has finished for 2 s, print where the main thread is (its
   saved PC and return address; map them with sh-elf-addr2line -e zelda.elf). */
static void* DcWatchdog_Thread(void* arg) {
    int last = -1;

    (void)arg;
    for (;;) {
        thd_sleep(2000);
        if (sFrameCount == last && sMainThread != NULL) {
            printf("WATCHDOG: no frame for 2 s, main pc=%08X pr=%08X\n", (unsigned)sMainThread->context.pc,
                   (unsigned)sMainThread->context.pr);
        }
        last = sFrameCount;
    }
    return NULL;
}
#endif

int main(int argc, char** argv) {
#ifdef DC_TEST_GARBAGE
    {
        /* Flycast starts with zeroed RAM; a real Dreamcast doesn't. Fill everything above the
           heap break (where every later malloc lands) up to just below this stack frame with
           pseudo-random data, so code that reads memory it never wrote misbehaves here too. */
        extern void* sbrk(intptr_t);
        u32* p = (u32*)(((uintptr_t)sbrk(0) + 31) & ~31u);
        u32* lim = (u32*)((uintptr_t)__builtin_frame_address(0) - 4096);
        u32 x = 0x9E3779B9u;
        u32 n = 0;

        while (p < lim) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            *p++ = x;
            n++;
        }
        printf("GARBAGE: filled %u KB above the heap break\n", (unsigned)(n / 256));
    }
#endif
    memset(&sTextureCache, 0, sizeof(sTextureCache));

    printf("=== MM DC ===\n");
#ifdef RENDER_240P
    if (vid_check_cable() != CT_VGA) {
        vid_set_mode(DM_320x240_NTSC, PM_RGB565);
    } else {
        vid_set_mode(DM_320x240_VGA, PM_RGB565);
    }
#endif
    pvr_init_params_t pvr_params = {
        /* TR_MOD (index 3) enabled for the Lens of Truth circle modifier volume */
        { PVR_BINSIZE_32, PVR_BINSIZE_0, PVR_BINSIZE_32, PVR_BINSIZE_16, PVR_BINSIZE_32 },
        1024 * 1024, 1, 0,
#ifndef DC_TR_AUTOSORT
        1, /* translucent list drawn in submission order, as the N64 draws it (-DDC_TR_AUTOSORT: by depth) */
#else
        0,
#endif
        6
    };
    pvr_init(&pvr_params);
#ifdef DC_DEBUG_INFO
    {
        /* count the PVR's out-of-memory / overflow interrupts (KOS hooks them only in its debug
           builds): a hardware-only cause of polygons missing for a frame (flicker) that Flycast
           does not model. Shown on the pause screen readout. */
        extern void DcPvrErr_Hook(void);
        DcPvrErr_Hook();
    }
#endif
#ifdef DC_DIAG
    DcDiag_Init(thd_get_current());
#endif
    DC_DIAG_STAGE("video ready");
    /* PT alpha reference: texels with alpha below it are discarded. Most cutouts are
       TEX_EDGE (CVG_X_ALPHA): the RDP keeps a texel whenever coverage x alpha is non-zero
       and the AA blend makes it near-solid, so a low-alpha texel still shows. At 0x80 the
       I4 mask of Igos du Ikana's floor (texels 80..240) punched holes in it. */
    *(volatile uint32_t *)0xA05F811C = 0x40;
#ifdef RENDER_240P
    PVR_SET(PVR_SCALER_CFG, 0x400);
#endif

    /* Pre-compile the 2D overlay colored header for fillrect.  */
    {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, PVR_LIST_OP_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = /* sDepthTestEnabled ? */ PVR_DEPTHCMP_GEQUAL /* : PVR_DEPTHCMP_ALWAYS */;
        cxt.depth.write = PVR_DEPTHWRITE_ENABLE;
        pvr_poly_compile(&sPvrHdrNoDepthCol, &cxt);
        sPvrNoDepthColList = PVR_LIST_OP_POLY;
    }

    {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY,
                      PVR_TXRFMT_ARGB1555,// | PVR_TXRFMT_NONTWIDDLED,
                      8, 8,
                      0,
                      PVR_FILTER_NONE);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
        cxt.depth.write = PVR_DEPTHWRITE_ENABLE;
        cxt.gen.specular = 1;
        cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
//        cxt.gen.alpha = 1;
        pvr_poly_compile(&sPvrHdrTex, &cxt);
    }

    {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, PVR_LIST_OP_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.gen.clip_mode = PVR_USERCLIP_INSIDE;
        cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
        cxt.depth.write = PVR_DEPTHWRITE_ENABLE;
        cxt.gen.specular = 1;
//        cxt.gen.alpha = 1;
        pvr_poly_compile(&sPvrHdrCol, &cxt);
    }

    {
        extern void DcFs_Probe(void);
        extern const char* gDcFsRoot;
        DC_DIAG_STAGE("looking for game files");
        DcFs_Probe(); /* /pc (dcload) or /cd (disc): sets gDcFsRoot for all asset loads */
        DC_DIAG_STAGE("game files on %s", gDcFsRoot);
    }

    if (gDcEnableAudio) {
        // Load audio data into RAM before audio system init
        extern void AudioRom_LoadAll(void);
        DC_DIAG_STAGE("loading audio banks");
        AudioRom_LoadAll();
    }

    {
        extern void DmaMgr_LoadAll(void);
        DC_DIAG_STAGE("loading resident files");
        DmaMgr_LoadAll();
        DC_DIAG_STAGE("resident files loaded");
    }

    sMainThread = thd_get_current();
#ifdef DC_BOOT_TRACE
    {
        kthread_attr_t attr = { 0 };

        attr.stack_size = 4096;
        attr.prio = PRIO_DEFAULT - 1; /* above the game, so it runs while the game spins */
        attr.label = "watchdog";
        thd_create_ex(&attr, DcWatchdog_Thread, NULL);
    }
#endif
#ifdef DC_PROFILE
    {
        extern void DcProf_Start(void* mainThread);
        DcProf_Start(sMainThread); /* src/dreamcast/dc_prof.c */
    }
#elif defined(DC_DEBUG_INFO)
    DcProf_StartVmu(); /* the VMU's debug pages (src/dreamcast/dc_prof.c) */
#endif
    vblank_handler_add(OnVBlank, NULL);

    __osTimerServicesInit();
    DC_DIAG_STAGE("starting game");
    Main(NULL);
    return 0;
}

#ifdef DC_PROF_FOCUS
/* -DDC_PROF_FOCUS_A=fn -DDC_PROF_FOCUS_B=fn pick the two functions */
#ifndef DC_PROF_FOCUS_A
#define DC_PROF_FOCUS_A emit_triangle_fast
#endif
#ifndef DC_PROF_FOCUS_B
#define DC_PROF_FOCUS_B handle_vtx
#endif
const void* const gDcProfFocus[2] = { (const void*)DC_PROF_FOCUS_A, (const void*)DC_PROF_FOCUS_B };
#endif
