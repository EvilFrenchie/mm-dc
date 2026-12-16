/*
 * VMU persistence for MM's flash saves (src/code/sys_flashrom.c keeps the 128 KB flash
 * image in RAM; this file loads it from and stores it to a VMU).
 *
 * The VMU file (MAJORA.SAV) is a VMU package whose data is:
 *     "MMF1", u32 image size, u32 LZ4 size, LZ4 block of the whole flash image.
 * An erased image packs to about 0.5 KB and two full files with backups to a few KB, so
 * it fits a VMU easily even though MM's flash is larger than a VMU (about 100 KB).
 *
 * The game writes a save as many page writes in a row. Each write marks the image dirty;
 * a background thread writes the file once writes have stopped for DC_VMU_SETTLE_MS, so
 * one save costs one VMU write. KOS's fs_vmu rewrites the whole file on close.
 */
#include <kos.h>
#include <dc/fs_vmu.h>
#include <dc/vmu_pkg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dc_lz4.h"
#include "dc_flash_vmu.h"

#define DC_VMU_FILE "MAJORA.SAV"
#define DC_VMU_SETTLE_MS 1000
#define DC_VMU_MAGIC 0x31464D4Du /* "MMF1" little-endian */

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

static u8* sImage;
static size_t sImageSize;
static volatile u32 sWriteGen;   /* bumped on every flash write */
static volatile u32 sStoredGen;  /* generation last written to a VMU */
static volatile u64 sLastWriteMs;
static semaphore_t sKick;
static kthread_t* sThread;
static u8 sIcon[512];
static int sIconReady;

static maple_device_t* DcVmu_Path(char* path, size_t size) {
    maple_device_t* dev = maple_enum_type(0, MAPLE_FUNC_MEMCARD);

    if (dev != NULL) {
        snprintf(path, size, "/vmu/%c%d/%s", 'a' + dev->port, dev->unit, DC_VMU_FILE);
    }
    return dev;
}

/* A plain 32x32 4bpp icon: a ring on a dark tile (drawn here, no game art). */
static void DcVmu_MakeIcon(vmu_pkg_t* pkg) {
    if (!sIconReady) {
        for (int y = 0; y < 32; y++) {
            for (int x = 0; x < 32; x += 2) {
                u8 px[2];
                for (int k = 0; k < 2; k++) {
                    int dx = x + k - 16, dy = y - 16;
                    int d2 = dx * dx + dy * dy;
                    px[k] = (d2 >= 9 * 9 && d2 <= 13 * 13) ? 2 : (d2 < 9 * 9 && (dx + dy) % 6 == 0) ? 3 : 1;
                }
                sIcon[(y * 32 + x) / 2] = (u8)((px[0] << 4) | px[1]);
            }
        }
        sIconReady = 1;
    }
    pkg->icon_cnt = 1;
    pkg->icon_anim_speed = 0;
    pkg->icon_data = sIcon;
    memset(pkg->icon_pal, 0, sizeof(pkg->icon_pal));
    pkg->icon_pal[1] = 0xF213; /* ARGB4444: dark violet */
    pkg->icon_pal[2] = 0xFEC4; /* gold ring */
    pkg->icon_pal[3] = 0xF8A4; /* dim gold */
}

static int DcVmu_Store(void) {
    char path[40];
    size_t cap, n;
    u8* buf;
    file_t f;
    vmu_pkg_t pkg;
    ssize_t w;
    int rc;

    if (DcVmu_Path(path, sizeof(path)) == NULL) {
        return 0;
    }
    cap = 12 + DcLz4_Bound(sImageSize);
    buf = malloc(cap);
    if (buf == NULL) {
        printf("FLASHVMU: no RAM to pack the save\n");
        return 0;
    }
    n = DcLz4_Compress(sImage, sImageSize, buf + 12, cap - 12);
    ((u32*)buf)[0] = DC_VMU_MAGIC;
    ((u32*)buf)[1] = (u32)sImageSize;
    ((u32*)buf)[2] = (u32)n;
    n += 12;

    f = fs_open(path, O_WRONLY | O_TRUNC);
    if (f == FILEHND_INVALID) {
        printf("FLASHVMU: cannot open %s for writing\n", path);
        free(buf);
        return 0;
    }
    memset(&pkg, 0, sizeof(pkg));
    strcpy(pkg.desc_short, "Majora's Mask");   /* <= 15 chars */
    strcpy(pkg.desc_long, "Majora's Mask DC save"); /* <= 31 chars */
    strcpy(pkg.app_id, "MM-DC");
    pkg.eyecatch_type = VMUPKG_EC_NONE;
    DcVmu_MakeIcon(&pkg);
    pkg.data_len = n;
    pkg.data = buf;
    if (fs_vmu_set_header(f, &pkg) < 0) {
        printf("FLASHVMU: fs_vmu_set_header failed\n");
    }
    w = fs_write(f, buf, n);
    rc = fs_close(f); /* fs_vmu writes the file here; negative = VMU full or removed */
    free(buf);
    if (w != (ssize_t)n || rc < 0) {
        printf("FLASHVMU: write to %s failed (wrote %ld of %u, close %d)\n", path, (long)w, (unsigned)n, rc);
        return 0;
    }
    printf("FLASHVMU: saved %u bytes to %s\n", (unsigned)n, path);
    return 1;
}

static void* DcVmu_Thread(void* arg) {
    (void)arg;
    for (;;) {
        u32 gen;

        sem_wait(&sKick);
        /* let the game finish its burst of page writes */
        while (timer_ms_gettime64() - sLastWriteMs < DC_VMU_SETTLE_MS) {
            thd_sleep(100);
        }
        gen = sWriteGen;
        if (gen == sStoredGen) {
            continue;
        }
        if (DcVmu_Store()) {
            sStoredGen = gen;
        }
        if (sWriteGen != sStoredGen) {
            sem_signal(&sKick); /* written to (or failed) meanwhile: try again */
            thd_sleep(1000);
        }
    }
    return NULL;
}

void DcFlashVmu_Init(void* image, size_t size) {
    char path[40];
    file_t f;

    sImage = image;
    sImageSize = size;
    sem_init(&sKick, 0);

    if (DcVmu_Path(path, sizeof(path)) == NULL) {
        printf("FLASHVMU: no memory card, saves last for this session only\n");
    } else if ((f = fs_open(path, O_RDONLY)) == FILEHND_INVALID) {
        printf("FLASHVMU: no %s yet, starting with empty files\n", path);
    } else {
        size_t len = fs_total(f);
        u8* buf = (len > 12 && len < 0x40000) ? malloc(len) : NULL;

        if (buf != NULL && fs_read(f, buf, len) == (ssize_t)len && ((u32*)buf)[0] == DC_VMU_MAGIC &&
            ((u32*)buf)[1] == size && ((u32*)buf)[2] <= len - 12 &&
            DcLz4_Decompress(buf + 12, ((u32*)buf)[2], image, size) == size) {
            printf("FLASHVMU: loaded %s (%u bytes)\n", path, (unsigned)len);
        } else {
            printf("FLASHVMU: %s is not a valid save, starting with empty files\n", path);
            memset(image, 0xFF, size);
        }
        free(buf);
        fs_close(f);
    }
    sWriteGen = sStoredGen = 0;
    sThread = thd_create(1, DcVmu_Thread, NULL);
    if (sThread != NULL) {
        thd_set_label(sThread, "vmu save");
    }
}

void DcFlashVmu_MarkDirty(void) {
    sLastWriteMs = timer_ms_gettime64();
    sWriteGen++;
    sem_signal(&sKick);
}
