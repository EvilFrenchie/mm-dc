/*
 * On-console profiling for real hardware (-DDC_PROFILE, with -DDC_HITCH_LOG -DDC_HITCH_QUIET
 * for the per-frame timers).
 *
 * Two outputs, neither needing a cable:
 *  - VMU screen (any VMU with an LCD), refreshed every second with the last second's frame
 *    stats: frame rate and late frames, game-thread busy %, worst frame, game update vs
 *    renderer time, PVR wait, audio thread, texture uploads and disc time.
 *  - A one-photo summary on the TV while the game is paused, covering play since the last
 *    unpause: frames, late frames, average/worst frame work, and where the frame's time goes
 *    in ms (game logic, the renderer split into vertices/triangles/combiner/textures/DL/2D,
 *    GPU wait, disc, audio thread, other threads), plus the five biggest functions.
 *    The timers give the top-level split; a sampling profiler splits the renderer: a
 *    high-priority thread wakes on every scheduler tick (~10 ms, drifting against the
 *    frame) and records which function the game thread was in. Functions are grouped by
 *    category (pc_tools/dc_prof_syms.py tags each one); small helpers (memcpy, sh4zam
 *    out-of-line calls, libgcc) are charged to their caller; kernel waits count as time
 *    lost to other threads.
 * The serial port (if a cable is attached) gets the summary plus every function's counts
 * ("PROF pc/pr") and the VMU lines every 10 s.
 */
#include <kos.h>
#include <dc/vmu_fb.h>
#include <dc/maple/vmu.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "dc_prof.h"

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

extern const char* gDcFsRoot;

volatile int gDcProfPaused;        /* set every frame by Play_Update */
volatile int gDcProfInVblankWait;  /* set by WaitForVBlank (main.c) */

/* must match CATEGORY_IDS in pc_tools/dc_prof_syms.py */
enum { CAT_GAME, CAT_OS, CAT_LIB, CAT_AUD, CAT_DISC, CAT_GPU, CAT_VTX, CAT_TRI, CAT_CMB, CAT_TEX, CAT_DL,
       CAT_2D, CAT_COUNT };

static kthread_t* sMain;
#ifdef DC_PROF_MUTEX
static void mutex_report(u32 frames);
#endif

/* ---- function table ---------------------------------------------------------------- */
static u32* sFnAddr;
static u8* sFnCat;
static u32 sFnCount;
static u32* sPcCount; /* samples whose PC is in function i */
static u32* sPrCount; /* samples whose return address is in function i */
static u32* sRoomPcCount; /* samples inside room-mesh calls whose PC is in function i */
static file_t sSymFile = FILEHND_INVALID;
static u32 sNamesBase, sNameOffBase;

static void prof_load_syms(void) {
    char path[64];
    u32 hdr[2], n, catBytes;

    snprintf(path, sizeof(path), "%s/assets_dc/prof_syms.bin", gDcFsRoot);
    sSymFile = fs_open(path, O_RDONLY);
    if (sSymFile == FILEHND_INVALID || fs_read(sSymFile, hdr, 8) != 8 || hdr[0] != 0x32595350u /* PSY2 */) {
        printf("PROF: no %s, profile will be timers only\n", path);
        return;
    }
    n = hdr[1];
    catBytes = (n + 3) & ~3u;
    sFnAddr = malloc(n * 4);
    sFnCat = malloc(catBytes);
    sPcCount = calloc(n, 4);
    sPrCount = calloc(n, 4);
    sRoomPcCount = calloc(n, 4);
    if (sFnAddr == NULL || sFnCat == NULL || sPcCount == NULL || sPrCount == NULL ||
        fs_read(sSymFile, sFnAddr, n * 4) != (ssize_t)(n * 4) ||
        fs_read(sSymFile, sFnCat, catBytes) != (ssize_t)catBytes) {
        printf("PROF: cannot load the function table (%u functions)\n", (unsigned)n);
        free(sFnAddr); free(sFnCat); free(sPcCount); free(sPrCount);
        sFnAddr = NULL; sFnCat = NULL; sPcCount = sPrCount = NULL;
        return;
    }
    sNameOffBase = 8 + n * 4 + catBytes;
    sNamesBase = sNameOffBase + n * 4;
    sFnCount = n;
    printf("PROF: %u functions\n", (unsigned)sFnCount);
}

static int prof_fn(u32 a) {
    int lo = 0, hi = (int)sFnCount - 1;

    if (sFnCount == 0 || a < sFnAddr[0]) return -1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (sFnAddr[mid] <= a) lo = mid; else hi = mid - 1;
    }
    return lo;
}

static void prof_name(int fn, char* out, size_t size) {
    u32 off;

    snprintf(out, size, "%08X", (unsigned)(fn >= 0 ? sFnAddr[fn] : 0));
    if (fn < 0 || sSymFile == FILEHND_INVALID) return;
    if (fs_seek(sSymFile, sNameOffBase + fn * 4, SEEK_SET) < 0 || fs_read(sSymFile, &off, 4) != 4) return;
    if (fs_seek(sSymFile, sNamesBase + off, SEEK_SET) < 0) return;
    if (fs_read(sSymFile, out, size - 1) <= 0) return;
    out[size - 1] = '\0';
}

/* ---- window: samples (profiler thread) and frame timers (game thread) -------------- */
typedef struct {
    u32 frames, late, maxWorkUs, loads, loadMaxMs;
    u32 loadMaxDiscMs, loadMaxUpdMs, loadMaxAtS; /* the longest load: disc, game logic, uptime */
    u64 workUs, updUs, rndUs, gpuUs, audUs, discUs, drawUs, roomUs, roomTris, tris, roomDirect, roomClip, vtx, drawn, emits;
    u32 tex;
    u32 over30, over25; /* estimated 30 fps frame (see acc_add) over 33.3 / 25 ms */
    u64 est30Us;
    u64 startMs, endMs;
} FrameAcc;

static u32 sRun, sIdle;
static u32 sCatCount[CAT_COUNT];
static u32 sRoomCat[CAT_COUNT]; /* samples taken inside room-mesh calls */
volatile int gDcProfInRoom;
static u64 sWindowStartMs;
static FrameAcc sWin;                 /* game thread */
static volatile int sWinResetReq;     /* profiler thread asks the game thread to clear sWin */

/* per-thread CPU time (KOS keeps it in ms) at the start of the window */
#define THD_MAX 32
static struct { int tid; u64 ms; } sThdBase[THD_MAX];
static int sThdBaseN;

static int thd_base_cb(kthread_t* t, void* d) {
    (void)d;
    if (sThdBaseN < THD_MAX) {
        sThdBase[sThdBaseN].tid = t->tid;
        sThdBase[sThdBaseN].ms = t->cpu_time.total;
        sThdBaseN++;
    }
    return 0;
}

static u64 sOtherThdMs; /* CPU of every thread but the game thread and idle, this window */
static int thd_other_cb(kthread_t* t, void* d) {
    u64 base = 0;

    (void)d;
    if (t == sMain || t->prio >= PRIO_MAX) return 0; /* the game thread; [idle] runs at PRIO_MAX */
    for (int i = 0; i < sThdBaseN; i++) {
        if (sThdBase[i].tid == t->tid) base = sThdBase[i].ms;
    }
    sOtherThdMs += t->cpu_time.total - base;
    return 0;
}

static int thd_report_cb(kthread_t* t, void* d) {
    u32 frames = *(u32*)d;
    u64 base = 0;

    for (int i = 0; i < sThdBaseN; i++) {
        if (sThdBase[i].tid == t->tid) base = sThdBase[i].ms;
    }
    u64 dms = t->cpu_time.total - base;
    if (dms > 0) {
        printf("PROFTHD %-16s prio %3d  %6u ms  %u.%02u ms/frame\n", thd_get_label(t), t->prio, (unsigned)dms,
               (unsigned)(dms / (frames ? frames : 1)), (unsigned)((dms * 100 / (frames ? frames : 1)) % 100));
    }
    return 0;
}

static void prof_reset(void) {
    sThdBaseN = 0;
    thd_each(thd_base_cb, NULL);
    if (sFnCount) {
        memset(sPcCount, 0, sFnCount * 4);
        memset(sPrCount, 0, sFnCount * 4);
    }
    memset(sCatCount, 0, sizeof(sCatCount));
    memset(sRoomCat, 0, sizeof(sRoomCat));
    sRun = sIdle = 0;
    sWindowStartMs = timer_ms_gettime64();
    sWinResetReq = 1;
}

#ifdef DC_PROF_FOCUS
/* Per-instruction histogram over a few functions (gDcProfFocus, set by the renderer):
   "PROF ins ADDR COUNT" lines, for mapping to source lines on the host. */
#define FOCUS_N 2
#define FOCUS_SPAN 0x2000
extern const void* const gDcProfFocus[FOCUS_N];
static uint16_t sFocusBins[FOCUS_N][FOCUS_SPAN / 2];
#endif

static void prof_sample(void) {
    int f, r, cat;

    if (sMain->state != STATE_READY || gDcProfInVblankWait) {
        sIdle++;
        return;
    }
    sRun++;
#ifdef DC_PROF_FOCUS
    for (int k = 0; k < FOCUS_N; k++) {
        u32 off = (u32)sMain->context.pc - (u32)(uintptr_t)gDcProfFocus[k];

        if (off < FOCUS_SPAN && sFocusBins[k][off / 2] < 0xFFFF) sFocusBins[k][off / 2]++;
    }
#endif
    f = prof_fn((u32)sMain->context.pc);
    r = prof_fn((u32)sMain->context.pr);
    if (f >= 0) sPcCount[f]++;
    if (f >= 0 && gDcProfInRoom && sRoomPcCount) sRoomPcCount[f]++;
    if (r >= 0) sPrCount[r]++;
    cat = (f >= 0) ? sFnCat[f] : CAT_GAME;
    if (cat == CAT_LIB) { /* helpers: charge the caller */
        cat = (r >= 0 && sFnCat[r] != CAT_LIB) ? sFnCat[r] : CAT_GAME;
    }
    sCatCount[cat]++;
    if (gDcProfInRoom) sRoomCat[cat]++;
}

/* ---- report ------------------------------------------------------------------------ */
#define REP_TOP 5
#define REP_LINES 34
static char sRep[REP_LINES][41];
static volatile int sRepLines;
static volatile int sRepGen;

/* "%u.%u" with one decimal from tenths */
#define T10(x) (unsigned)((x) / 10), (unsigned)((x) % 10)

static void prof_build_report(void) {
    FrameAcc w = sWin; /* game thread is paused in the menu; a torn read only skews one frame */
    u32 secs = (u32)((timer_ms_gettime64() - sWindowStartMs) / 1000);
    u32 nf = w.frames ? w.frames : 1;
    /* per-frame averages in tenths of a ms */
    u32 work = (u32)(w.workUs / nf / 100), upd = (u32)(w.updUs / nf / 100), rnd = (u32)(w.rndUs / nf / 100);
    u32 gpu = (u32)(w.gpuUs / nf / 100), aud = (u32)(w.audUs / nf / 100), disc = (u32)(w.discUs / nf / 100);
    u32 rcat[] = { CAT_VTX, CAT_TRI, CAT_CMB, CAT_TEX, CAT_DL, CAT_2D };
    const char* rname[] = { "vertices", "triangles", "combiner/state", "textures", "DL walk/other", "2D rects/bg" };
    u32 rsum = 0, other;
    int n = 0, top[REP_TOP], k;
    char name[33];

    for (k = 0; k < 6; k++) rsum += sCatCount[rcat[k]];
    /* other threads (audio, loaders, this profiler): KOS's per-thread CPU accounting. (Samples
       that land in kernel code are not used for this: ticks that arrive with interrupts off are
       delivered at the next irq_restore, so they pile up in places like mutex_unlock.) */
    sOtherThdMs = 0;
    thd_each(thd_other_cb, NULL);
    other = (u32)(sOtherThdMs * 10 / (w.frames + w.loads ? w.frames + w.loads : 1));

    sRepLines = 0;
    snprintf(sRep[n++], 41, "PROFILE %us  %u frames  %u late", (unsigned)secs, (unsigned)w.frames,
             (unsigned)w.late);
    snprintf(sRep[n++], 41, "frame work avg %u.%u  worst %u ms", T10(work), (unsigned)(w.maxWorkUs / 1000));
    if (w.loads) {
        snprintf(sRep[n++], 41, "  %u load(s) left out, longest %u ms", (unsigned)w.loads, (unsigned)w.loadMaxMs);
        snprintf(sRep[n++], 41, "  that one: disc %u, logic %u ms, at %us", (unsigned)w.loadMaxDiscMs,
                 (unsigned)w.loadMaxUpdMs, (unsigned)w.loadMaxAtS);
    } else {
        snprintf(sRep[n++], 41, "  (budget 50 ms at 20 fps)");
    }
    snprintf(sRep[n++], 41, "game logic           %3u.%u ms", T10(upd));
    snprintf(sRep[n++], 41, "  of which drawing   %3u.%u ms", T10((u32)(w.drawUs / nf / 100)));
    snprintf(sRep[n++], 41, "renderer             %3u.%u ms", T10(rnd));
    for (k = 0; k < 6; k++) {
        u32 v = rsum ? (u32)((u64)rnd * sCatCount[rcat[k]] / rsum) : 0;
        snprintf(sRep[n++], 41, "  %-18s %3u.%u", rname[k], T10(v));
    }
    snprintf(sRep[n++], 41, "  room meshes %u.%u ms, %u/%u tris", T10((u32)(w.roomUs / nf / 100)),
             (unsigned)(w.roomTris / nf), (unsigned)(w.tris / nf));
    snprintf(sRep[n++], 41, "  room direct %u clipped %u per frame", (unsigned)(w.roomDirect / nf),
             (unsigned)(w.roomClip / nf));
    {
        /* room-mesh time split like the renderer: vtx/tri/cmb/tex/dl, tenths of a ms */
        u32 rr = 0, room = (u32)(w.roomUs / nf / 100), q[5];

        for (k = 0; k < 5; k++) rr += sRoomCat[rcat[k]];
        for (k = 0; k < 5; k++) q[k] = rr ? (u32)((u64)room * sRoomCat[rcat[k]] / rr) : 0;
        snprintf(sRep[n++], 41, " room v%u t%u c%u x%u d%u", (unsigned)q[0], (unsigned)q[1], (unsigned)q[2],
                 (unsigned)q[3], (unsigned)q[4]);
    }
    snprintf(sRep[n++], 41, "  vtx %u tris drawn %u emits %u", (unsigned)(w.vtx / nf), (unsigned)(w.drawn / nf),
             (unsigned)(w.emits / nf));
    snprintf(sRep[n++], 41, "waiting on GPU       %3u.%u ms", T10(gpu));
    snprintf(sRep[n++], 41, "disc (game thread)   %3u.%u ms", T10(disc));
    snprintf(sRep[n++], 41, "other threads (CPU)  %3u.%u ms", T10(other));
    snprintf(sRep[n++], 41, "  of which audio     %3u.%u ms", T10(aud));
    snprintf(sRep[n++], 41, "texture uploads      %u", (unsigned)w.tex);
    snprintf(sRep[n++], 41, "30fps est %u.%u ms >33:%u%% >25:%u%%", T10((u32)(w.est30Us / nf / 100)),
             (unsigned)(w.over30 * 100 / nf), (unsigned)(w.over25 * 100 / nf));
    snprintf(sRep[n++], 41, "top functions (%% of work)");
    /* top functions, leaving out kernel waits and helpers */
    for (k = 0; k < REP_TOP; k++) top[k] = -1;
    for (u32 i = 0; i < sFnCount; i++) {
        u32 c = sPcCount[i];
        if (c == 0 || sFnCat[i] == CAT_OS || sFnCat[i] == CAT_LIB) continue;
        if (top[REP_TOP - 1] >= 0 && c <= sPcCount[top[REP_TOP - 1]]) continue;
        int j = REP_TOP - 1;
        while (j > 0 && (top[j - 1] < 0 || c > sPcCount[top[j - 1]])) {
            top[j] = top[j - 1];
            j--;
        }
        top[j] = (int)i;
    }
    for (k = 0; k < REP_TOP && top[k] >= 0; k++) {
        u32 pm = sRun ? (u32)((1000ull * sPcCount[top[k]]) / sRun) : 0;
        prof_name(top[k], name, 31);
        snprintf(sRep[n++], 41, "%3u.%u %s", T10(pm), name);
    }
    sRepGen++;
    sRepLines = n;

    /* serial copy: the summary, then every function's counts */
    for (k = 0; k < n; k++) printf("PROFREP %s\n", sRep[k]);
    printf("PROF: %u samples running, %u waiting\n", (unsigned)sRun, (unsigned)sIdle);
    {
        u32 frames = w.frames + w.loads;
        thd_each(thd_report_cb, &frames);
#ifdef DC_PROF_MUTEX
        mutex_report(frames);
#endif
    }
    for (u32 i = 0; i < sFnCount; i++) {
        if (sPcCount[i]) printf("PROF pc %08X %u\n", (unsigned)sFnAddr[i], (unsigned)sPcCount[i]);
    }
    for (u32 i = 0; i < sFnCount; i++) {
        if (sPrCount[i]) printf("PROF pr %08X %u\n", (unsigned)sFnAddr[i], (unsigned)sPrCount[i]);
        if (sRoomPcCount && sRoomPcCount[i]) printf("PROF rpc %08X %u\n", (unsigned)sFnAddr[i], (unsigned)sRoomPcCount[i]);
    }
#ifdef DC_PROF_FOCUS
    for (int k = 0; k < FOCUS_N; k++) {
        for (u32 b = 0; b < FOCUS_SPAN / 2; b++) {
            if (sFocusBins[k][b]) {
                printf("PROF ins %08X %u\n", (unsigned)((u32)(uintptr_t)gDcProfFocus[k] + b * 2), (unsigned)sFocusBins[k][b]);
            }
        }
    }
#endif
    printf("PROF: done\n");
}

#ifdef DC_PROF_MUTEX
/* Diagnostic (link with EXTRA_LDFLAGS=-Wl,--wrap=mutex_unlock): counts mutex_unlock calls
   by call site, printed with the report. */
extern int __real_mutex_unlock(mutex_t* m);
static u32 sMuAddr[256], sMuCount[256];
static u64 sMuNs[256];
int __wrap_mutex_unlock(mutex_t* m) {
    u32 a = (u32)(uintptr_t)__builtin_return_address(0);
    u32 h = (a >> 1) & 255;
    u64 t0 = timer_ns_gettime64();
    int r = __real_mutex_unlock(m);
    u64 dt = timer_ns_gettime64() - t0;
    for (int i = 0; i < 256; i++, h = (h + 1) & 255) {
        if (sMuAddr[h] == a) { sMuCount[h]++; sMuNs[h] += dt; break; }
        if (sMuAddr[h] == 0) { sMuAddr[h] = a; sMuCount[h] = 1; sMuNs[h] = dt; break; }
    }
    return r;
}
static void mutex_report(u32 frames) {
    for (int i = 0; i < 256; i++) {
        if (sMuCount[i] >= frames) {
            printf("PROFMUTEX %08X %u calls, %u/frame, %u us/frame inside (incl. any thread it woke)\n",
                   (unsigned)sMuAddr[i], (unsigned)sMuCount[i], (unsigned)(sMuCount[i] / (frames ? frames : 1)),
                   (unsigned)(sMuNs[i] / 1000 / (frames ? frames : 1)));
        }
        sMuCount[i] = 0;
        sMuNs[i] = 0;
    }
}
#endif

int DcProf_ReportGen(void) {
    return sRepGen;
}

int DcProf_ReportLines(const char** lines, int max) {
    int n = sRepLines;

    if (!gDcProfPaused) return 0;
    if (n > max) n = max;
    for (int k = 0; k < n; k++) lines[k] = sRep[k];
    return n;
}

static void* prof_thread(void* arg) {
    int wasPaused = 0;
#ifdef DC_PROFILE_END_S
    int autoDone = 0;
#endif

    (void)arg;
    prof_load_syms();
    prof_reset();
    for (;;) {
        thd_sleep(1); /* next scheduler tick */
#ifdef DC_PROFILE_END_S
#ifdef DC_PROFILE_START_S
        /* ... over a window that starts later than boot (the title screen's intro) */
        {
            static int sStarted;
            if (!sStarted && timer_ms_gettime64() >= DC_PROFILE_START_S * 1000ull) {
                sStarted = 1;
                prof_reset();
            }
        }
#endif
        /* unattended runs (Flycast harness): one report at a fixed time */
        if (!autoDone && timer_ms_gettime64() >= DC_PROFILE_END_S * 1000ull) {
            autoDone = 1;
            prof_build_report();
            prof_reset();
        }
#endif
        if (gDcProfPaused) {
            if (!wasPaused) {
                /* disc reads (names) and serial output: below the game, so the pause menu
                   keeps running while the report is built */
                wasPaused = 1;
                thd_set_prio(thd_get_current(), PRIO_DEFAULT + 1);
                prof_build_report();
                thd_set_prio(thd_get_current(), 1);
            }
            continue;
        }
        if (wasPaused) {
            wasPaused = 0;
            prof_reset();
        }
        prof_sample();
    }
    return NULL;
}

/* ---- per-frame stats: window totals and the VMU's 1-second view --------------------- */
static FrameAcc sAcc;            /* game thread only */
static FrameAcc sSnap;           /* handed to the VMU thread */
static volatile int sTakeReq, sSnapReady;

#define LOAD_FRAME_US 300000 /* a frame this long is a scene load: listed apart, kept out of the averages */
static void acc_add(FrameAcc* a, const DcProfFrame* f) {
    if (f->workUs >= LOAD_FRAME_US) {
        a->loads++;
        if (f->workUs / 1000 > a->loadMaxMs) {
            a->loadMaxMs = f->workUs / 1000;
            a->loadMaxDiscMs = f->discUs / 1000;
            a->loadMaxUpdMs = f->updateUs / 1000;
            a->loadMaxAtS = (u32)(timer_ms_gettime64() / 1000);
        }
        return;
    }
    a->frames++;
    if (f->vblanks > f->targetVblanks) a->late++;
    if (f->workUs > a->maxWorkUs) a->maxWorkUs = f->workUs;
    a->workUs += f->workUs;
    a->updUs += f->updateUs;
    a->rndUs += f->renderUs;
    a->gpuUs += f->gpuWaitUs;
    a->audUs += f->audioUs;
    a->discUs += f->discUs;
    a->drawUs += f->drawUs;
    a->roomUs += f->roomUs;
    a->roomTris += f->roomTris;
    a->tris += f->tris;
    a->roomDirect += f->roomDirect;
    a->roomClip += f->roomClip;
    a->vtx += f->vtx;
    a->drawn += f->drawn;
    a->emits += f->emits;
    a->tex += f->texUploads;
    {
        /* 30 fps with interpolation (logic stays 20 Hz): every displayed frame redraws and
           renders, the logic part runs on 2 frames of 3. Busy time excludes the GPU wait. */
        u32 drawUs = f->drawUs < f->updateUs ? f->drawUs : f->updateUs;
        u32 logicUs = f->updateUs - drawUs;
        u32 busyUs = f->workUs > f->gpuWaitUs ? f->workUs - f->gpuWaitUs : 0;
        u32 est = busyUs > logicUs / 3 ? busyUs - logicUs / 3 : 0;

        a->est30Us += est;
        if (est > 33333) a->over30++;
        if (est > 25000) a->over25++;
    }
}

volatile DcDbgState gDcDbgState;
u32 gDcProfDrawUs;
DcLongFrame gDcLongFrames[DC_LONG_FRAMES];

uint32_t DcProf_NowUs(void) {
    return (uint32_t)timer_us_gettime64();
}

uint32_t DcProf_NowS(void) {
    return (uint32_t)(timer_ms_gettime64() / 1000);
}

static uint16_t ms16(uint32_t us) {
    return (us / 1000 > 0xFFFF) ? 0xFFFF : (uint16_t)(us / 1000);
}

void DcProf_Frame(const DcProfFrame* f) {
    if (f->workUs >= 100000) {
        DcLongFrame* l = &gDcLongFrames[0];

        memmove(&gDcLongFrames[1], &gDcLongFrames[0], sizeof(gDcLongFrames) - sizeof(gDcLongFrames[0]));
        l->stampS = (uint32_t)(timer_ms_gettime64() / 1000);
        l->workMs = ms16(f->workUs);
        l->updMs = ms16(f->updateUs);
        l->rndMs = ms16(f->renderUs);
        l->gpuMs = ms16(f->gpuWaitUs);
        l->discMs = ms16(f->discUs);
        l->tex = (f->texUploads > 0xFFFF) ? 0xFFFF : (uint16_t)f->texUploads;
        l->scene = gDcDbgState.scene;
        l->room = gDcDbgState.room;
        l->paused = (uint8_t)(gDcProfPaused != 0);
    }
    if (sWinResetReq) {
        memset(&sWin, 0, sizeof(sWin));
        sWinResetReq = 0;
    }
    if (!gDcProfPaused) acc_add(&sWin, f);

    if (sAcc.startMs == 0) sAcc.startMs = timer_ms_gettime64();
    acc_add(&sAcc, f);
    if (sTakeReq) {
        sAcc.endMs = timer_ms_gettime64();
        sSnap = sAcc;
        memset(&sAcc, 0, sizeof(sAcc));
        sAcc.startMs = sSnap.endMs;
        sTakeReq = 0;
        sSnapReady = 1;
    }
}

static void vmu_present_all(const vmufb_t* fb) {
    maple_device_t* dev;

    for (int i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_LCD)) != NULL; i++) {
        vmufb_present(fb, dev);
    }
}

char gDcPerfLines[5][16];

/* The VMU's second page: where the game is and how much memory is left. */
static void vmu_state_lines(char line[5][16]) {
    DcDbgState st = *(const DcDbgState*)&gDcDbgState;
    struct mallinfo mi = mallinfo();
    extern void* sbrk(intptr_t);
    uint32_t top = (uint32_t)(uintptr_t)sbrk(0);
    uint32_t ramK = (uint32_t)(mi.fordblks / 1024) + ((0x8D000000u - top) / 1024);

    if (st.valid) {
        snprintf(line[0], 16, "SC%02X R%d", (unsigned)(st.scene & 0xFF), (int)st.room);
        snprintf(line[1], 16, "EN%04X", (unsigned)st.entrance);
        snprintf(line[2], 16, "D%u %02u:%02u", (unsigned)st.day, (unsigned)((st.time * 24u) >> 16),
                 (unsigned)(((st.time * 1440u) >> 16) % 60));
    } else {
        snprintf(line[0], 16, "NOT IN PLAY");
        line[1][0] = line[2][0] = 0;
    }
    snprintf(line[3], 16, "RAM %4uK", (unsigned)ramK);
    snprintf(line[4], 16, "VRM %4uK", (unsigned)(pvr_mem_available() / 1024));
}

static void* vmu_thread(void* arg) {
    static vmufb_t fb;
    char line[5][16];
    uint32_t sec = 0;

    (void)arg;
    for (;;) {
        thd_sleep(1000);
        sSnapReady = 0;
        sTakeReq = 1;
        for (int i = 0; i < 20 && !sSnapReady; i++) thd_sleep(50);
        if (!sSnapReady) continue;

        FrameAcc a = sSnap;
        u32 ms = (u32)(a.endMs - a.startMs);
        u32 n = a.frames ? a.frames : 1;
        u32 fps10 = ms ? (u32)((a.frames * 10000ull) / ms) : 0;
        u32 busy = ms ? (u32)((a.workUs / 10) / ms) : 0; /* % of wall time */

        /* 12 columns x 5 rows (4x6 font) */
        snprintf(line[0], 16, "FPS%2u.%u L%u", (unsigned)(fps10 / 10), (unsigned)(fps10 % 10), (unsigned)a.late);
        snprintf(line[1], 16, "CPU%3u%% M%u", (unsigned)busy, (unsigned)(a.maxWorkUs / 1000));
        snprintf(line[2], 16, "UP%u RN%u", (unsigned)(a.updUs / n / 1000), (unsigned)(a.rndUs / n / 1000));
        snprintf(line[3], 16, "GP%u AU%u", (unsigned)(a.gpuUs / n / 1000), (unsigned)(a.audUs / n / 1000));
        snprintf(line[4], 16, "TX%u DS%u", (unsigned)a.tex, (unsigned)(a.discUs / 1000));
        memcpy(gDcPerfLines, line, sizeof(gDcPerfLines));
#ifdef DC_DEBUG_INFO
        /* three pages, 2 s each: performance, where the game is, then the status screen
           (hearts, rupees, day and time; src/dreamcast/vmu_status.c draws that one) */
        {
            extern volatile int gDcVmuStatusHold;
            const uint32_t page = (sec++ / 2) % 3;

            gDcVmuStatusHold = (page != 2);
            if (page == 2) continue;
            if (page == 1) vmu_state_lines(line);
        }
#endif
        vmufb_clear(&fb);
        for (int r = 0; r < 5; r++) {
            vmufb_print_string_into(&fb, NULL, 0, r * 6 + 1, 48, 6, 0, line[r]);
        }
        vmu_present_all(&fb);
#ifdef DC_PROFILE
        {
            static u32 sEcho;
            if ((++sEcho % 10) == 0) { /* serial copy, every 10 s */
                printf("VMUPERF %s | %s | %s | %s | %s\n", line[0], line[1], line[2], line[3], line[4]);
            }
        }
#endif
    }
    return NULL;
}

void DcProf_StartVmu(void) {
    kthread_attr_t attr;

    memset(&attr, 0, sizeof(attr));
    attr.stack_size = 32 * 1024;
    attr.prio = PRIO_DEFAULT + 2; /* LCD writes wait on the maple bus: never on the game thread */
    attr.label = "vmu debug";
    thd_create_ex(&attr, vmu_thread, NULL);
}

void DcProf_Start(void* mainThread) {
    kthread_attr_t attr;

    sMain = (kthread_t*)mainThread;
    memset(&attr, 0, sizeof(attr));
    attr.stack_size = 32 * 1024; /* disc file reads (fs_iso9660) need more than 8 KB */
    attr.prio = 1;               /* above everything, so it runs on every tick */
    attr.label = "profiler";
    thd_create_ex(&attr, prof_thread, NULL);

    memset(&attr, 0, sizeof(attr));
    attr.stack_size = 32 * 1024;
    attr.prio = PRIO_DEFAULT + 2; /* LCD writes wait on the maple bus: never on the game thread */
    attr.label = "vmu perf";
    thd_create_ex(&attr, vmu_thread, NULL);
}
