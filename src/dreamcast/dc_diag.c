/*
 * Real-hardware diagnostics without a serial cable (-DDC_DIAG).
 *
 * On a real Dreamcast, KallistiOS reports a crash on the serial port and stops, so without
 * a cable a fault looks like a black screen. This file puts the information on the TV and
 * the VMU instead:
 *  - Boot stages: DcDiag_Stage() lines are drawn straight into the displayed framebuffer
 *    until the game's first frame, so a hang during start-up shows the step it stopped at.
 *  - Crash reporter: CPU exceptions (address error, illegal instruction, FPU) and failed
 *    asserts draw the exception, PC, PR, fault address, registers, the current thread, the
 *    last stage and a few return addresses found on the stack, then stop.
 *  - Stall watchdog: if no frame finishes for DIAG_STALL_S seconds, the game thread's PC,
 *    PR, state, what it waits on and stack return addresses go on the TV and the VMU.
 * Addresses are symbolized offline against the ELF of the same build (sh-elf-addr2line).
 */
#include <kos.h>
#include <assert.h>
#include <arch/irq.h>
#include <dc/minifont.h>
#include <dc/vmu_fb.h>
#include <dc/maple/vmu.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "dc_diag.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

#define DIAG_LINES 22
#define DIAG_STALL_S 12
#define DIAG_X 40
#define DIAG_Y 32

extern char sDiagEtext[] __asm__("__etext"); /* end of code (linker symbol _etext) */

static char sStage[DIAG_LINES][64];
static int sStageN;
static volatile int sBootScreen = 1; /* draw stages until the game's first frame */
static volatile u32 sFrames;
static kthread_t* sMain;
static char sBuildId[32];

/* ---- framebuffer text ---------------------------------------------------------------- */
/* The displayed framebuffer, from the PVR's read registers (16 bpp only). */
static u16* diag_fb(int* stride) {
    u32 ctrl = *(volatile u32*)0xA05F8044; /* FB_R_CTRL */
    u32 depth = (ctrl >> 2) & 3;
    u32 sof1 = *(volatile u32*)0xA05F8050 & 0x00FFFFFC;

    if (depth > 1) {
        return NULL; /* 24/32 bpp: not drawn */
    }
    *stride = 640;
    return (u16*)(0xA5000000 + sof1);
}

static void diag_draw_lines(char lines[][64], int n, int y0, u16 bg, u8 r, u8 g, u8 b) {
    int stride;
    u16* fb = diag_fb(&stride);

    if (fb == NULL) return;
    minifont_set_color(r, g, b);
    for (int i = 0; i < n; i++) {
        u16* row = fb + (y0 + i * 18) * stride + DIAG_X;
        for (int y = 0; y < 18; y++) {
            for (int x = -4; x < 560; x++) row[y * stride + x] = bg;
        }
        minifont_draw_str(row + stride, stride, lines[i]);
    }
}

static void diag_draw_stages(void) {
    diag_draw_lines(sStage, sStageN, DIAG_Y, 0x0000, 0xC0, 0xD0, 0xFF);
}

void DcDiag_Stage(const char* fmt, ...) {
    va_list ap;
    char line[64];
    u32 ms = (u32)timer_ms_gettime64();

    va_start(ap, fmt);
    snprintf(line, sizeof(line), "%3u.%u ", (unsigned)(ms / 1000), (unsigned)((ms / 100) % 10));
    vsnprintf(line + strlen(line), sizeof(line) - strlen(line), fmt, ap);
    va_end(ap);
    if (sStageN == DIAG_LINES) {
        memmove(sStage[0], sStage[1], sizeof(sStage[0]) * (DIAG_LINES - 1));
        sStageN--;
    }
    strcpy(sStage[sStageN++], line);
    printf("DIAG %s\n", line);
    if (sBootScreen) diag_draw_stages();
}

void DcDiag_FrameTick(void) {
    if (sFrames == 0) DcDiag_Stage("first frame drawn");
    sFrames++;
    sBootScreen = 0;
}

/* ---- shared report pieces --------------------------------------------------------------- */
static int is_code(u32 a) {
    return a >= 0x8C010000u && a < (u32)(uintptr_t)sDiagEtext && (a & 1) == 0;
}

/* Up to `max` words on the stack that look like return addresses into our code. */
static int stack_returns(u32 sp, u32* out, int max) {
    int n = 0;

    if (sp < 0x8C000000u || sp >= 0x8D000000u || (sp & 3)) return 0;
    for (int i = 0; i < 256 && n < max; i++) {
        u32 v = ((const u32*)(uintptr_t)sp)[i];
        if ((uintptr_t)(sp + i * 4) >= 0x8D000000u) break;
        if (is_code(v)) out[n++] = v;
    }
    return n;
}

static void report(char lines[][64], int n, u16 bg) {
    int stride;
    u16* fb = diag_fb(&stride);

    /* paint the whole safe area so the report is readable over any frame */
    if (fb != NULL) {
        for (int y = DIAG_Y - 8; y < DIAG_Y + DIAG_LINES * 18 + 8 && y < 480; y++) {
            for (int x = DIAG_X - 8; x < 600; x++) fb[y * stride + x] = bg;
        }
    }
    diag_draw_lines(lines, n, DIAG_Y, bg, 0xFF, 0xFF, 0xFF);
    for (int i = 0; i < n; i++) dbgio_printf("DIAGREPORT %s\n", lines[i]);
}

static const char* exc_name(u32 code) {
    switch (code) {
        case EXC_DATA_ADDRESS_READ: return "address error (read)";
        case EXC_DATA_ADDRESS_WRITE: return "address error (write)";
        case EXC_ILLEGAL_INSTR: return "illegal instruction";
        case EXC_SLOT_ILLEGAL_INSTR: return "illegal slot instruction";
        case EXC_FPU: return "FPU exception";
        case EXC_GENERAL_FPU: return "FPU disabled";
        case EXC_SLOT_FPU: return "FPU disabled (slot)";
        default: return "exception";
    }
}

/* ---- crash reporter (runs in the exception handler, interrupts off) ---------------------- */
static void diag_exception(irq_t code, irq_context_t* ctx, void* data) {
    char lines[DIAG_LINES][64];
    u32 tea = *(volatile u32*)0xFF00000C; /* fault address for address errors */
    u32 ret[6];
    int n = 0, nr;
    kthread_t* cur = thd_get_current();

    (void)data;
    snprintf(lines[n++], 64, "CRASH: %s (%03X)  build %s", exc_name(code), (unsigned)code, sBuildId);
    snprintf(lines[n++], 64, "PC %08X  PR %08X  addr %08X", (unsigned)ctx->pc, (unsigned)ctx->pr, (unsigned)tea);
    snprintf(lines[n++], 64, "thread %s  (%s)", cur ? thd_get_label(cur) : "?",
             (cur == sMain) ? "game" : "other");
    snprintf(lines[n++], 64, "r0 %08X r1 %08X r2 %08X r3 %08X", (unsigned)ctx->r[0], (unsigned)ctx->r[1],
             (unsigned)ctx->r[2], (unsigned)ctx->r[3]);
    snprintf(lines[n++], 64, "r4 %08X r5 %08X r6 %08X r7 %08X", (unsigned)ctx->r[4], (unsigned)ctx->r[5],
             (unsigned)ctx->r[6], (unsigned)ctx->r[7]);
    snprintf(lines[n++], 64, "r14 %08X  r15 %08X  frames %u", (unsigned)ctx->r[14], (unsigned)ctx->r[15],
             (unsigned)sFrames);
    {
        extern void DcDisc_ErrLine(char* buf, int n);

        DcDisc_ErrLine(lines[n++], 64); /* disc read errors since boot */
    }
#ifdef DC_OVL_CHECK
    {
        extern void DcOvlCheck_Line(char* buf, int n, int i);

        for (int i = 0; i < 5 && n < DIAG_LINES - 8; i++) {
            DcOvlCheck_Line(lines[n], 64, i);
            if (lines[n][0] == 0) break;
            n++;
        }
    }
#endif
    nr = stack_returns(ctx->r[15], ret, 6);
    snprintf(lines[n++], 64, "stack:");
    for (int i = 0; i < nr; i += 3) {
        char* l = lines[n++];
        l[0] = 0;
        for (int k = i; k < nr && k < i + 3; k++) sprintf(l + strlen(l), " %08X", (unsigned)ret[k]);
    }
    snprintf(lines[n++], 64, "last steps:");
    for (int i = (sStageN > 6 ? sStageN - 6 : 0); i < sStageN && n < DIAG_LINES; i++) {
        snprintf(lines[n++], 64, "%s", sStage[i]);
    }
    report(lines, n, 0x8000); /* dark red */
    for (;;) {
    }
}

static void diag_assert(const char* file, int line, const char* expr, const char* msg, const char* func) {
    char lines[DIAG_LINES][64];
    int n = 0;
    const char* base = strrchr(file, '/');

    irq_disable();
    snprintf(lines[n++], 64, "ASSERT failed  build %s", sBuildId);
    snprintf(lines[n++], 64, "%s:%d %s", base ? base + 1 : file, line, func ? func : "");
    snprintf(lines[n++], 64, "%.60s", expr ? expr : "");
    if (msg) snprintf(lines[n++], 64, "%.60s", msg);
    snprintf(lines[n++], 64, "last steps:");
    for (int i = (sStageN > 6 ? sStageN - 6 : 0); i < sStageN; i++) snprintf(lines[n++], 64, "%s", sStage[i]);
    report(lines, n, 0x8000);
    for (;;) {
    }
}

void DcDiag_Fail(const char* what) {
    diag_assert(__FILE__, __LINE__, what, "forced report (test)", __func__);
}

/* ---- stall watchdog ----------------------------------------------------------------------- */
static void vmu_show(const char* l0, const char* l1, const char* l2, const char* l3, const char* l4) {
    static vmufb_t fb;
    const char* l[5] = { l0, l1, l2, l3, l4 };
    maple_device_t* dev;

    vmufb_clear(&fb);
    for (int r = 0; r < 5; r++) {
        if (l[r]) vmufb_print_string_into(&fb, NULL, 0, r * 6 + 1, 48, 6, 0, l[r]);
    }
    for (int i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_LCD)) != NULL; i++) vmufb_present(&fb, dev);
}

static void* diag_watchdog(void* arg) {
    u32 last = 0, still = 0;
    int reported = 0;

    (void)arg;
    for (;;) {
        thd_sleep(1000);
        if (sFrames != last) {
            last = sFrames;
            still = 0;
            reported = 0;
            continue;
        }
        if (++still < DIAG_STALL_S || reported) continue;
        reported = 1;
        {
            char lines[DIAG_LINES][64], v0[16], v1[16], v2[16];
            u32 ret[9];
            int n = 0, nr;
            irq_context_t* c = &sMain->context;

            snprintf(lines[n++], 64, "STALL: no frame for %us  build %s", (unsigned)still, sBuildId);
            snprintf(lines[n++], 64, "game thread PC %08X  PR %08X", (unsigned)c->pc, (unsigned)c->pr);
            snprintf(lines[n++], 64, "state %d  waiting on %.30s", (int)sMain->state,
                     sMain->wait_msg ? sMain->wait_msg : "-");
            {
                extern volatile const char* gDcDiagDiscName;
                extern volatile uint64_t gDcDiagDiscT0;
                const char* dn = (const char*)gDcDiagDiscName;
                if (dn != NULL)
                    snprintf(lines[n++], 64, "disc: reading %.32s for %ums", dn,
                             (unsigned)(timer_ms_gettime64() - gDcDiagDiscT0));
                else
                    snprintf(lines[n++], 64, "disc: idle");
            }
            {
                extern void DcDisc_ErrLine(char* buf, int n);

                DcDisc_ErrLine(lines[n++], 64);
            }
#ifdef DC_OVL_CHECK
            {
                extern void DcOvlCheck_Line(char* buf, int n, int i);

                for (int i = 0; i < 5 && n < DIAG_LINES - 8; i++) {
                    DcOvlCheck_Line(lines[n], 64, i);
                    if (lines[n][0] == 0) break;
                    n++;
                }
            }
#endif
            snprintf(lines[n++], 64, "frames %u  up %us", (unsigned)sFrames,
                     (unsigned)(timer_ms_gettime64() / 1000));
            nr = stack_returns(c->r[15], ret, 9);
            snprintf(lines[n++], 64, "stack:");
            for (int i = 0; i < nr; i += 3) {
                char* l = lines[n++];
                l[0] = 0;
                for (int k = i; k < nr && k < i + 3; k++) sprintf(l + strlen(l), " %08X", (unsigned)ret[k]);
            }
            snprintf(lines[n++], 64, "last steps:");
            for (int i = (sStageN > 8 ? sStageN - 8 : 0); i < sStageN && n < DIAG_LINES; i++) {
                snprintf(lines[n++], 64, "%s", sStage[i]);
            }
            report(lines, n, 0x0010); /* dark blue */
            snprintf(v0, sizeof(v0), "STALL %us", (unsigned)still);
            snprintf(v1, sizeof(v1), "PC%08X", (unsigned)c->pc);
            snprintf(v2, sizeof(v2), "PR%08X", (unsigned)c->pr);
            vmu_show(v0, v1, v2, sStageN ? sStage[sStageN - 1] + 6 : "", sBuildId);
        }
    }
    return NULL;
}

void DcDiag_Init(void* mainThread) {
    static const irq_t codes[] = { EXC_DATA_ADDRESS_READ, EXC_DATA_ADDRESS_WRITE, EXC_ILLEGAL_INSTR,
                                   EXC_SLOT_ILLEGAL_INSTR, EXC_FPU, EXC_GENERAL_FPU, EXC_SLOT_FPU };
    kthread_attr_t attr;

    sMain = (kthread_t*)mainThread;
    snprintf(sBuildId, sizeof(sBuildId), "%s", DC_DIAG_BUILD_ID);
    for (u32 i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        irq_set_handler(codes[i], diag_exception, NULL);
    }
    assert_set_handler(diag_assert);

    memset(&attr, 0, sizeof(attr));
    attr.stack_size = 16 * 1024;
    attr.prio = 1; /* runs even if the game thread spins */
    attr.label = "diag watchdog";
    thd_create_ex(&attr, diag_watchdog, NULL);
    DcDiag_Stage("diagnostics on, build %s", sBuildId);
}
