/*
 * VMU status screen: hearts, rupees, dungeon keys, magic and the in-game clock on the
 * 48x32 LCD of every VMU that has one.
 *
 * Play_Update hands over a snapshot every frame (DcVmuStatus_Set). A low-priority
 * thread redraws the LCD at most 4 times a second, and only when the picture changed:
 * an LCD write is a maple bus transfer that waits for the next vblank, so it must not
 * run on the game thread. Outside gameplay (title, file select) no snapshots arrive and
 * the screen is cleared.
 */
#include <kos.h>
#include <dc/vmu_fb.h>
#include <dc/maple/vmu.h>
#include <string.h>
#include <stdio.h>

#include "vmu_status.h"

#define VMU_STATUS_PERIOD_MS 250
#define VMU_STATUS_STALE_MS 1000 /* no snapshot for this long = not in gameplay */

static mutex_t sLock = MUTEX_INITIALIZER;
static DcVmuStatus sPending;
static volatile uint64_t sPendingMs = 0;
static int sStarted = 0;
/* Set while another page owns the LCD (the debug pages of DC_DEBUG_INFO builds, dc_prof.c):
   nothing is drawn, and the status is drawn afresh when the hold ends. */
volatile int gDcVmuStatusHold = 0;

/* Small pixel glyphs, 'X' = lit. */
static const char* const sHeartFull[] = { "X.X", "XXX", ".X." };
static const char* const sHeartPart[] = { "X..", "XX.", ".X." };
static const char* const sHeartEmpty[] = { "X.X", "...", ".X." };
static const char* const sGem[] = { "..X..", ".X.X.", "X...X", "X...X", "X...X", ".X.X.", "..X.." };
static const char* const sKey[] = { ".XXX.", ".X.X.", ".XXX.", "..X..", "..XX.", "..X..", "..XX." };
static const char* const sSun[] = { "X..X..X", ".X.X.X.", "..XXX..", "XXXXXXX", "..XXX..", ".X.X.X.", "X..X..X" };
static const char* const sMoon[] = { "..XXX..", ".XX....", "XX.....", "XX.....", "XX.....", ".XX....", "..XXX.." };

static void Vmu_SetPixel(vmufb_t* fb, int x, int y) {
    uint8_t* bits = (uint8_t*)fb->data;
    int i = y * VMU_SCREEN_WIDTH + x;

    if (x >= 0 && x < VMU_SCREEN_WIDTH && y >= 0 && y < VMU_SCREEN_HEIGHT) {
        bits[i / 8] |= 0x80 >> (i % 8);
    }
}

static void Vmu_DrawGlyph(vmufb_t* fb, int x, int y, const char* const* rows, int h) {
    int r;
    int c;

    for (r = 0; r < h; r++) {
        for (c = 0; rows[r][c] != '\0'; c++) {
            if (rows[r][c] == 'X') {
                Vmu_SetPixel(fb, x + c, y + r);
            }
        }
    }
}

static void Vmu_Text(vmufb_t* fb, int x, int y, const char* str) {
    vmufb_print_string_into(fb, NULL, x, y, VMU_SCREEN_WIDTH - x, 6, 0, str);
}

static void Vmu_Render(vmufb_t* fb, const DcVmuStatus* s) {
    char buf[16];
    int hearts = s->healthCapacity / 16;
    int i;

    vmufb_clear(fb);

    /* hearts: up to 20, two rows of ten */
    if (hearts > 20) {
        hearts = 20;
    }
    for (i = 0; i < hearts; i++) {
        int x = 4 + (i % 10) * 4;
        int y = (i / 10) * 4;
        int units = s->health - i * 16;

        if (units >= 16) {
            Vmu_DrawGlyph(fb, x, y, sHeartFull, 3);
        } else if (units > 0) {
            Vmu_DrawGlyph(fb, x, y, sHeartPart, 3);
        } else {
            Vmu_DrawGlyph(fb, x, y, sHeartEmpty, 3);
        }
    }

    /* rupees, and small keys in dungeons that use them */
    Vmu_DrawGlyph(fb, 0, 8, sGem, 7);
    snprintf(buf, sizeof(buf), "%u", (unsigned)s->rupees);
    Vmu_Text(fb, 7, 9, buf);
    if (s->keys >= 0) {
        Vmu_DrawGlyph(fb, 31, 8, sKey, 7);
        snprintf(buf, sizeof(buf), "%d", (s->keys > 99) ? 99 : s->keys);
        Vmu_Text(fb, 38, 9, buf);
    }

    /* magic bar */
    if (s->magicCapacity > 0) {
        int fill = (s->magic * 46) / s->magicCapacity;
        int x;

        if (fill > 46) {
            fill = 46;
        }
        for (x = 0; x < 48; x++) {
            Vmu_SetPixel(fb, x, 17);
            Vmu_SetPixel(fb, x, 21);
        }
        for (i = 18; i <= 20; i++) {
            Vmu_SetPixel(fb, 0, i);
            Vmu_SetPixel(fb, 47, i);
            for (x = 1; x <= fill; x++) {
                Vmu_SetPixel(fb, x, i);
            }
        }
    }

    /* clock: sun 6:00-18:00, moon otherwise */
    {
        unsigned minutes = ((unsigned)s->dayTime * (24 * 60)) >> 16;
        unsigned hour = minutes / 60;

        Vmu_DrawGlyph(fb, 0, 25, (hour >= 6 && hour < 18) ? sSun : sMoon, 7);
        snprintf(buf, sizeof(buf), "%02u:%02u", hour, minutes % 60);
        Vmu_Text(fb, 9, 26, buf);
        snprintf(buf, sizeof(buf), "D%d", (s->day > 99) ? 99 : (int)s->day);
        Vmu_Text(fb, 33, 26, buf);
    }
}

static void Vmu_PresentAll(const vmufb_t* fb) {
    maple_device_t* dev;
    int i;

    for (i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_LCD)) != NULL; i++) {
        vmufb_present(fb, dev);
    }
}

static void* Vmu_StatusThread(void* arg) {
    static vmufb_t sFb;
    DcVmuStatus shown;
    int haveShown = 0; /* 0 = blank on screen, 1 = `shown` on screen */

    (void)arg;
    for (;;) {
        DcVmuStatus now;
        int live;

        thd_sleep(VMU_STATUS_PERIOD_MS);
        if (gDcVmuStatusHold) {
            haveShown = 0; /* the other page is on screen now */
            continue;
        }

        mutex_lock(&sLock);
        now = sPending;
        live = (timer_ms_gettime64() - sPendingMs) < VMU_STATUS_STALE_MS;
        mutex_unlock(&sLock);

        if (!live) {
            if (haveShown) {
                vmufb_clear(&sFb);
                Vmu_PresentAll(&sFb);
                haveShown = 0;
            }
            continue;
        }
        if (haveShown && memcmp(&now, &shown, sizeof(now)) == 0) {
            continue;
        }
        Vmu_Render(&sFb, &now);
#ifdef DC_TEST_VMU_DUMP
        /* -DDC_TEST_VMU_DUMP: the picture as text on the serial log (Flycast runs can't show it) */
        {
            const uint8_t* bits = (const uint8_t*)sFb.data;

            printf("VMUSTATUS hp %u/%u rupees %u magic %d/%d keys %d day %d time %04X\n", now.health,
                   now.healthCapacity, now.rupees, now.magic, now.magicCapacity, now.keys, (int)now.day, now.dayTime);
            for (int y = 0; y < VMU_SCREEN_HEIGHT; y++) {
                char row[VMU_SCREEN_WIDTH + 1];

                for (int x = 0; x < VMU_SCREEN_WIDTH; x++) {
                    const int i = y * VMU_SCREEN_WIDTH + x;
                    row[x] = (bits[i >> 3] & (0x80 >> (i & 7))) ? '#' : '.';
                }
                row[VMU_SCREEN_WIDTH] = 0;
                printf("VMUROW %s\n", row);
            }
        }
#endif
        Vmu_PresentAll(&sFb);
        shown = now;
        haveShown = 1;
    }
    return NULL;
}

void DcVmuStatus_Set(const DcVmuStatus* status) {
    mutex_lock(&sLock);
    sPending = *status;
    sPendingMs = timer_ms_gettime64();
    mutex_unlock(&sLock);

    if (!sStarted) {
        kthread_attr_t attr;

        sStarted = 1;
        memset(&attr, 0, sizeof(attr));
        attr.stack_size = 8 * 1024;
        attr.prio = PRIO_DEFAULT + 2; /* below the game and the disc keep-alive */
        attr.label = "vmu status";
        attr.disable_tls = true;
        if (thd_create_ex(&attr, Vmu_StatusThread, NULL) == NULL) {
            printf("VMU: status thread not started\n");
        }
    }
}
