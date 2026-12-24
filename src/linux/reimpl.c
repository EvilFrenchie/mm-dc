// OS function stubs


#include "padmgr.h"
#include "dreamcast/dc_diag.h"
#include "controller.h"
#include "ultra64.h"
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include "z64dma.h"

#include "dreamcast/vrom_table.h"
#include <kos.h>
#define NORETURN




// Sound stub threading shit
u64 aspMainDataEnd[1] = {0};
u64 aspMainDataStart[1] = {0};

// Sequence-to-soundfont lookup table, read from the ROM's gSequenceFontTable by
// pc_tools/dc_audio_headers.py (u16 offsets stored little-endian).
u8 gSequenceFontTable[] __attribute__((aligned(4))) = {
#include "assets/audio/sequence_font_table.inc"
};


u64 aspMainTextStart[1] = {0};

//u8 Sequence_109_Size[1] = {0}; // TODO: Determine proper type
//u8 Sequence_109_Start[1] = {0}; // TODO: Determine proper type

/* Where the runtime asset files live: "/pc" (dcload host filesystem) or "/cd"
 * (a burned/ODE disc made by `make -f Makefile.dc cdi`). Probed once at boot,
 * same scheme as the MK64/SF64 ports. */
const char* gDcFsRoot = "/pc";

/*
 * Direct disc reads for assets_dc/ (disc boots only).
 * Through KOS's iso9660 + stdio, every fopen re-scans the ~1000-entry assets_dc
 * directory (it does not fit the 16-sector directory cache), costing 0.1-0.6 s, and
 * stdio then reads 1 KB at a time, one disc command per sector (~8 ms/KB). Instead the
 * directory is parsed once at boot into a hash-sorted index (name -> sector, size),
 * and reads go straight to cdrom_read_sectors_ex as multi-sector DMA reads. Names
 * not in the index (or any failure) fall back to the stdio path.
 */
typedef struct {
    u32 hash;
    u32 sector; /* cdrom_read_sectors_ex sector number (ISO extent + 150) */
    u32 size;
} DcDiscFile;

#include "dreamcast/dc_lz4.h"

#define DCDISC_BOUNCE_SECTORS 16
static u8 __attribute__((aligned(32))) sDiscBounce[DCDISC_BOUNCE_SECTORS * 2048];
static DcDiscFile* sDiscIndex = NULL;
static u32 sDiscCount = 0;

/* FNV-1a over the upper-cased name, stopping at the ISO ";1" version suffix. */
static u32 DcDisc_HashName(const char* name, size_t len, const char* suffix) {
    u32 h = 2166136261u;
    size_t i;

    for (i = 0; i < len && name[i] != ';' && name[i] != '\0'; i++) {
        char c = name[i];
        h = (h ^ (u8)((c >= 'a' && c <= 'z') ? c - 32 : c)) * 16777619u;
    }
    for (; suffix != NULL && *suffix != '\0'; suffix++) {
        char c = *suffix;
        h = (h ^ (u8)((c >= 'a' && c <= 'z') ? c - 32 : c)) * 16777619u;
    }
    return h;
}

static volatile u64 sDiscLastReadMs = 0; /* last game read (keep-alive reads excluded) */
static volatile u64 sDiscLastAnyMs = 0;  /* last read of any kind */
static volatile u32 sDiscLastSector = 0; /* where the last game read started */

/* One attempt per read. A retry loop (sleeps, then a drive reset before the last try) was
   added for the freeze on closing the pause menu, which turned out to be the libultra thread
   queue (src/libultra/os/thread.c); on a CD-R the drive struggles with it only stretched each
   bad read into seconds. A failed read falls back to stdio, which reads the same sectors. */
/* Disc read error counts since boot, on the stall and crash screens and the pause debug block
   (DcDisc_ErrLine): F sector reads the drive failed, S stdio reads (the fallback for a failed
   sector read, or a file outside the sector index), H short stdio reads left zero-filled. */
volatile u32 gDcDiscFail, gDcDiscStdio, gDcDiscShort;
void DcDisc_ErrLine(char* buf, int n) {
    snprintf(buf, n, "DISC F%u S%u H%u", (unsigned)gDcDiscFail, (unsigned)gDcDiscStdio, (unsigned)gDcDiscShort);
}

#ifdef DC_OVL_CHECK
/* -DDC_OVL_CHECK (test discs): overlay statics that the game changed at runtime and that a fresh
   N64 overlay load would have restored (pc_tools/dc_ovl_statics.py; the Bg_Breakwall crash). The
   first few distinct ones are kept for the pause screen and the crash/stall screens. */
static char sOvlDirty[4][40];
static u32 sOvlDirtyN;
void DcOvlCheck_Report(const char* file, const char* name) {
    const char* b = strrchr(file, '/');
    char line[40];
    u32 i;

    b = b ? b + 1 : file;
    if (b[0] == 'z' && b[1] == '_') b += 2;
    snprintf(line, sizeof(line), "%.*s:%s", (int)(strcspn(b, ".")), b, name);
    printf("OVLDIRTY %s %s\n", file, name);
    for (i = 0; i < sOvlDirtyN && i < 4; i++) {
        if (strcmp(sOvlDirty[i], line) == 0) return;
    }
    if (sOvlDirtyN < 4) memcpy(sOvlDirty[sOvlDirtyN], line, sizeof(line));
    sOvlDirtyN++;
}
/* line 0: the count; lines 1..4: the first distinct ones ("" when none) */
void DcOvlCheck_Line(char* buf, int n, int i) {
    if (i == 0) snprintf(buf, n, "OVLDIRTY %u", (unsigned)sOvlDirtyN);
    else if (i <= 4 && (u32)(i - 1) < sOvlDirtyN) snprintf(buf, n, " %s", sOvlDirty[i - 1]);
    else buf[0] = 0;
}
#endif
static int DcDisc_ReadSectors(void* dst, u32 sector, u32 count) {
    int ok = (cdrom_read_sectors_ex(dst, sector, count, true) == ERR_OK) ? 0 : -1;

    if (ok != 0) gDcDiscFail++;
#ifdef DC_TEST_DISC_DELAY_MS
    thd_sleep(DC_TEST_DISC_DELAY_MS); /* test: a slow drive (a struggling CD-R) */
#endif
#ifdef DC_HITCH_LOG
    extern u32 gDcHitchDiscCmds;
    gDcHitchDiscCmds++;
#endif

    sDiscLastSector = sector;
    sDiscLastReadMs = sDiscLastAnyMs = timer_ms_gettime64();
    return ok;
}

/*
 * Drive keep-alive. On real hardware the drive spins down after sitting idle (e.g. in
 * the pause menu), and the next read then pays a spin-up: a single 1 KB read was seen
 * taking 1.8 s. While the game is active, read one sector whenever the drive has been
 * idle for 3 s so it stays spinning. After 5 minutes without any game read (player
 * away), let it spin down.
 * The sector read is just behind the last game read: a short, quiet seek that leaves
 * the head where the game's data is (an early version read the volume descriptor
 * near the start of the data track -- on a padded disc that was a full-stroke seek
 * each way, audible and costly for the next game read). It alternates 128/256
 * sectors back so the drive's read-ahead buffer can't answer it without the disc.
 */
#define DCDISC_KEEPALIVE_IDLE_MS (3 * 1000)
#define DCDISC_KEEPALIVE_GIVEUP_MS (5 * 60 * 1000)

static void* DcDisc_KeepAliveThread(void* arg) {
    static u8 __attribute__((aligned(32))) sKeepAliveBuf[2048];
    u32 firstSector = (u32)(uintptr_t)arg; /* start of the data track's file area */
    u32 n = 0;

    for (;;) {
        u64 now;

        thd_sleep(1000);
        now = timer_ms_gettime64();
        if ((now - sDiscLastReadMs > DCDISC_KEEPALIVE_GIVEUP_MS) || (now - sDiscLastAnyMs < DCDISC_KEEPALIVE_IDLE_MS)) {
            continue;
        }
        {
            u32 back = (n++ & 1) ? 256 : 128;
            u32 target = sDiscLastSector;

            target = (target > firstSector + back) ? target - back : firstSector;
            cdrom_read_sectors_ex(sKeepAliveBuf, target, 1, true);
#ifdef DC_PERF_HUD_PRINT
            if (n <= 3) {
                printf("DCDISC keep-alive read at sector %u (last game read %u)\n", (unsigned)target,
                       (unsigned)sDiscLastSector);
            }
#endif
        }
        sDiscLastAnyMs = timer_ms_gettime64();

    }
    return NULL;
}

static void DcDisc_StartKeepAlive(u32 firstSector) {
    kthread_attr_t attr;
#ifdef DC_EXP_NOKEEPALIVE
    (void)firstSector;
    return;
#endif

    memset(&attr, 0, sizeof(attr));
    attr.stack_size = 8 * 1024;
    attr.prio = PRIO_DEFAULT + 1; /* below the game thread */
    attr.label = "disc keep-alive";
    attr.disable_tls = true;
    if (thd_create_ex(&attr, DcDisc_KeepAliveThread, (void*)(uintptr_t)firstSector) == NULL) {
        printf("DCDISC: keep-alive thread not started\n");
    }
}

/* Sectors currently held by sDiscBounce (a read-ahead cache): the game reads a file in
   chunks (~8-12 KB, rarely 32-byte aligned), and each chunk used to cost a disc command
   (~16 ms each in Flycast, plus seek on hardware) even when the next chunk sat in the same
   sectors. A bounce read now fills the whole buffer (up to the end of the file), and later
   chunks inside it are copied from RAM. Callers hold sDmaLock, like every sDiscBounce user. */
static u32 sBounceSec, sBounceCount;

/* Archive members (HUD item icons, map pieces) are 2-4 KB at scattered offsets: reading
   ahead to fill the 32 KB buffer cost ~15 ms each (Flycast) and was rarely used. While
   on, reads by the calling thread fetch only the sectors asked for (sys_cmpdma.c). */
static kthread_t* volatile sDiscExactThread;
void DcDisc_ExactReads(int on) {
    sDiscExactThread = on ? thd_get_current() : NULL;
}
#ifdef DC_HITCH_LOG
u32 gDcHitchDiscCmds;
#endif

/* Read [offset, offset + len) of a file whose data starts at `sector` and is `fileSize` long. */
static int DcDisc_ReadRange(u32 sector, u32 offset, u8* dst, u32 len, u32 fileSize) {
    u32 fileSectors = (fileSize + 2047) / 2048;

    while (len > 0) {
        u32 sec = sector + offset / 2048;
        u32 skip = offset % 2048;

        if (sBounceCount != 0 && sec >= sBounceSec && sec < sBounceSec + sBounceCount) {
            /* in the read-ahead buffer */
            u32 at = (sec - sBounceSec) * 2048 + skip;
            u32 take = sBounceCount * 2048 - at;

            if (take > len) {
                take = len;
            }
            memcpy(dst, sDiscBounce + at, take);
            dst += take;
            offset += take;
            len -= take;
        } else if ((skip == 0) && (len >= 2048) && (((uintptr_t)dst & 31) == 0)) {
            /* sector-aligned and DMA-aligned: straight into the destination */
            u32 n = len / 2048;

            if (n > 512) {
                n = 512;
            }
            if (DcDisc_ReadSectors(dst, sec, n) != 0) {
                return -1;
            }
            n *= 2048;
            dst += n;
            offset += n;
            len -= n;
        } else {
            /* fill the buffer from `sec`, as far as the file goes; files over 1 MB are read at
               random (the 6 MB ADPCM pool), and so are archive members (DcDisc_ExactReads),
               so there only what was asked for */
            u32 n = (fileSize > 0x100000 || (sDiscExactThread != NULL && thd_get_current() == sDiscExactThread))
                        ? (skip + len + 2047) / 2048
                        : sector + fileSectors - sec;

            if (n > DCDISC_BOUNCE_SECTORS) {
                n = DCDISC_BOUNCE_SECTORS;
            }
            if (n == 0) {
                n = 1;
            }
            sBounceCount = 0;
            if (DcDisc_ReadSectors(sDiscBounce, sec, n) != 0) {
                return -1;
            }
            sBounceSec = sec;
            sBounceCount = n;
        }
    }
    return 0;
}

static const DcDiscFile* DcDisc_Find(const char* name, const char* suffix) {
    u32 h = DcDisc_HashName(name, strlen(name), suffix);
    u32 lo = 0;
    u32 hi = sDiscCount;

    while (lo < hi) {
        u32 mid = (lo + hi) / 2;

        if (sDiscIndex[mid].hash < h) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if ((lo < sDiscCount) && (sDiscIndex[lo].hash == h) && (sDiscIndex[lo].sector != 0)) {
        return &sDiscIndex[lo];
    }
    return NULL;
}

static int DcDisc_CompareHash(const void* a, const void* b) {
    u32 ha = ((const DcDiscFile*)a)->hash;
    u32 hb = ((const DcDiscFile*)b)->hash;

    return (ha > hb) - (ha < hb);
}

/* Read a whole ISO directory into a temporary buffer (caller frees). */
static u8* DcDisc_ReadDir(u32 extent, u32 size) {
    u32 sectors = (size + 2047) / 2048;
    u8* buf = memalign(32, sectors * 2048);

    if (buf == NULL || DcDisc_ReadSectors(buf, extent + 150, sectors) != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* Walk directory records; calls fn for each real entry (not "." / ".."). */
static void DcDisc_ForEachRecord(const u8* dir, u32 size, void (*fn)(const u8* rec, void* arg), void* arg) {
    u32 p = 0;

    while (p < size) {
        u32 len = dir[p];

        if (len == 0) {
            p = (p / 2048 + 1) * 2048; /* records never straddle sectors: skip padding */
            continue;
        }
        if (!(dir[p + 32] == 1 && dir[p + 33] <= 1)) {
            fn(&dir[p], arg);
        }
        p += len;
    }
}

static u32 DcDisc_Le32(const u8* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
}

static void DcDisc_FindAssetsDir(const u8* rec, void* arg) {
    u32* out = arg;

    if ((rec[25] & 2) && rec[32] == 9 && memcmp(&rec[33], "ASSETS_DC", 9) == 0) {
        out[0] = DcDisc_Le32(&rec[2]);
        out[1] = DcDisc_Le32(&rec[10]);
    }
}

static void DcDisc_AddFile(const u8* rec, void* arg) {
    (void)arg;
    if (!(rec[25] & 2)) {
        DcDiscFile* f = &sDiscIndex[sDiscCount++];

        f->hash = DcDisc_HashName((const char*)&rec[33], rec[32], NULL);
        f->sector = DcDisc_Le32(&rec[2]) + 150;
        f->size = DcDisc_Le32(&rec[10]);
    }
}

static void DcDisc_CountFile(const u8* rec, void* arg) {
    if (!(rec[25] & 2)) {
        (*(u32*)arg)++;
    }
}

static void DcDisc_BuildIndex(void) {
    cd_toc_t toc;
    u32 base;
    u32 assets[2] = { 0, 0 };
    u32 count = 0;
    u32 i;
    u8* dir;
    u64 t0 = timer_ms_gettime64();

    if (cdrom_read_toc(&toc, false) != ERR_OK || (base = cdrom_locate_data_track(&toc)) == 0 ||
        DcDisc_ReadSectors(sDiscBounce, base + 16, 1) != 0 || memcmp(sDiscBounce, "\001CD001", 6) != 0) {
        printf("DCDISC: no ISO9660 volume, using stdio\n");
        return;
    }
    dir = DcDisc_ReadDir(DcDisc_Le32(&sDiscBounce[156 + 2]), DcDisc_Le32(&sDiscBounce[156 + 10]));
    if (dir == NULL) {
        return;
    }
    DcDisc_ForEachRecord(dir, DcDisc_Le32(&sDiscBounce[156 + 10]), DcDisc_FindAssetsDir, assets);
    free(dir);
    if (assets[0] == 0 || (dir = DcDisc_ReadDir(assets[0], assets[1])) == NULL) {
        printf("DCDISC: assets_dc directory not found, using stdio\n");
        return;
    }
    DcDisc_ForEachRecord(dir, assets[1], DcDisc_CountFile, &count);
    sDiscIndex = malloc(count * sizeof(DcDiscFile));
    if (sDiscIndex != NULL) {
        DcDisc_ForEachRecord(dir, assets[1], DcDisc_AddFile, NULL);
        qsort(sDiscIndex, sDiscCount, sizeof(DcDiscFile), DcDisc_CompareHash);
        /* hash collisions: disable both entries so those names use stdio */
        for (i = 1; i < sDiscCount; i++) {
            if (sDiscIndex[i].hash == sDiscIndex[i - 1].hash) {
                sDiscIndex[i].sector = sDiscIndex[i - 1].sector = 0;
            }
        }
    }
    free(dir);
    printf("DCDISC: indexed %u assets_dc files in %u ms\n", (unsigned)sDiscCount,
           (unsigned)(timer_ms_gettime64() - t0));
    DcDisc_StartKeepAlive(base + 16);
}

/*
 * Packed reads. pc_tools/dc_pack_disc.py writes <name>.lzd (chunked LZ4, about 55% of the
 * size) next to most .bin files; a big read (a whole file, or most of one: the pause menu's
 * icon archives) takes the .lzd instead when the whole .lzd is smaller than the range.
 * It is read in one command into the tail of the destination and decoded chunk by chunk
 * toward the front. Each chunk's packed data is copied to sDiscBounce before it is decoded,
 * so decoding chunk k only has to stay clear of chunk k + 1's packed data; where it would
 * not (near the end), all of the remaining packed data is copied aside at once. The packer
 * only writes files for which that works; anything unexpected reads the rest from the .bin.
 * Callers hold sDmaLock (sDiscBounce is the staging area, so its read-ahead is dropped).
 */
/* LZ4 chunk decode buffer, shared with the packed resident files (DcLzc_Read) */
#define DCLZC_CHUNK_MAX 16384
static u8 __attribute__((aligned(32))) sDcLzcBounce[DCLZC_CHUNK_MAX];
static mutex_t sDcLzcLock = RECURSIVE_MUTEX_INITIALIZER;

#define DCDISC_STAGE (30 * 1024) /* pc_tools/dc_pack_disc.py STAGE */
#define DCDISC_PACK_MAX_CHUNKS 64
#ifdef DC_HITCH_LOG
u32 gDcDiscPackedReads, gDcDiscPackedSaved;
#endif

/* Reads [offset, offset + len) of the file. Used when the whole .lzd fits in that range: it
   is read into the range's tail and the chunks the range touches are decoded, toward the
   front; a chunk only partly inside the range is decoded aside and the part copied. For a
   whole-file read the packer guarantees the in-place rule; for a smaller range the packed
   data sits that much earlier, and the check below stages or falls back when needed. */
static int DcDisc_ReadPacked(const DcDiscFile* f, const DcDiscFile* z, u32 offset, u8* dst, u32 len) {
    u32 offs[DCDISC_PACK_MAX_CHUNKS + 1];
    u32 sectors = (z->size + 2047) / 2048;
    u32 bytes = sectors * 2048;
    u32 end = offset + len;
    u8* base;
    u32 rel, hdr, chunk, n, k, last, staged = (u32)-1;
    const u32* h;

    if (bytes + 32 > len) {
        return 0;
    }
    base = (u8*)(((uintptr_t)dst + len - bytes) & ~(uintptr_t)31);
    rel = (u32)(base - dst);
    sBounceCount = 0;
    if (DcDisc_ReadRange(z->sector, 0, base, bytes, bytes) != 0) {
        return 0;
    }
    h = (const u32*)base;
    chunk = h[2];
    n = h[3];
    hdr = 16 + (n + 1) * 4;
    if (memcmp(base, "LZC1", 4) != 0 || h[1] != f->size || chunk == 0 || chunk > DCLZC_CHUNK_MAX || n == 0 ||
        n > DCDISC_PACK_MAX_CHUNKS || (n - 1) * chunk >= f->size || n * chunk < f->size || hdr > z->size ||
        end > f->size) {
        return 0;
    }
    memcpy(offs, h + 4, (n + 1) * 4);
    if (offs[n] > z->size - hdr) {
        return 0;
    }
    last = (end - 1) / chunk;
    for (k = offset / chunk; k <= last; k++) {
        u32 out = k * chunk; /* file offset of this chunk */
        u32 csize = (out + chunk <= f->size) ? chunk : f->size - out;
        u32 clen = offs[k + 1] - offs[k];
        u32 from = (out > offset) ? out : offset;
        u32 to = (out + csize < end) ? out + csize : end;
        const u8* src;

        if (offs[k + 1] < offs[k]) {
            break;
        }
        if (staged != (u32)-1) {
            src = sDiscBounce + (offs[k] - offs[staged]);
        } else if (k < last && out + chunk - offset > rel + hdr + offs[k + 1]) {
            /* this chunk would reach the next one's packed data: stage everything left */
            if (offs[last + 1] - offs[k] > DCDISC_STAGE) {
                break;
            }
            memcpy(sDiscBounce, base + hdr + offs[k], offs[last + 1] - offs[k]);
            staged = k;
            src = sDiscBounce;
        } else {
            if (clen > DCDISC_STAGE) {
                break;
            }
            memcpy(sDiscBounce, base + hdr + offs[k], clen);
            src = sDiscBounce;
        }
        if (from != out || to != out + csize) {
            /* only part of this chunk is wanted: decode aside, copy the part */
            int ok;

            mutex_lock(&sDcLzcLock);
            ok = (DcLz4_Decompress(src, clen, sDcLzcBounce, csize) == csize);
            if (ok) {
                memcpy(dst + (from - offset), sDcLzcBounce + (from - out), to - from);
            }
            mutex_unlock(&sDcLzcLock);
            if (!ok) {
                break;
            }
        } else if (DcLz4_Decompress(src, clen, dst + (out - offset), csize) != csize) {
            break;
        }
    }
    if (k <= last) {
        /* unexpected: the rest comes from the .bin */
        u32 from = (k * chunk > offset) ? k * chunk : offset;

        printf("DCDISC: packed read of %u-byte file stopped at chunk %u, reading the rest\n", (unsigned)f->size,
               (unsigned)k);
        if (DcDisc_ReadRange(f->sector, from, dst + (from - offset), end - from, f->size) != 0) {
            return -1;
        }
    }
#ifdef DC_HITCH_LOG
    gDcDiscPackedReads++;
    gDcDiscPackedSaved += len - z->size;
#endif
    return 1;
}

/* Read [offset, offset + size) of assets_dc/<name><suffix> into dst, zero-filling past
   the end of the file. Returns 1 on success, 0 if the caller should use stdio. */
static int DcDisc_Read(const char* name, const char* suffix, u32 offset, void* dst, u32 size) {
    const DcDiscFile* f;
    u32 avail;
    int packed = 0;

    if (sDiscIndex == NULL || (f = DcDisc_Find(name, suffix)) == NULL) {
        return 0;
    }
    avail = (offset < f->size) ? f->size - offset : 0;
    if (avail > size) {
        avail = size;
    }
#ifndef DC_DISC_NO_PACKED
    /* big reads only: the whole .lzd must fit in the range (checked in DcDisc_ReadPacked) */
    if (avail >= 8192 && strcmp(suffix, ".bin") == 0 &&
        !(sBounceCount != 0 && f->sector + offset / 2048 >= sBounceSec &&
          f->sector + (offset + avail - 1) / 2048 < sBounceSec + sBounceCount)) { /* not already read ahead */
        const DcDiscFile* z = DcDisc_Find(name, ".lzd");
        int r = (z != NULL && z->size + 2048 + 32 <= avail) ? DcDisc_ReadPacked(f, z, offset, dst, avail) : 0;

        if (r < 0) {
            printf("DCDISC: read error on %s%s, using stdio\n", name, suffix);
            return 0;
        }
        packed = (r > 0);
    }
#endif
    if (avail > 0 && !packed && DcDisc_ReadRange(f->sector, offset, dst, avail, f->size) != 0) {
        printf("DCDISC: read error on %s%s, using stdio\n", name, suffix);
        return 0;
    }
    if (avail < size) {
        memset((u8*)dst + avail, 0, size - avail);
    }
    return 1;
}

static const VromEntry* find_segment(uintptr_t vrom);

/*
 * ROM reads can come from the game thread, the background loader and the audio thread.
 * Data already in RAM is copied without a lock; the asset cache (shared inflate bounce
 * buffer) and the disc paths (shared sector bounce buffer, stdio fallback state) each
 * have their own lock, so a cache hit never waits behind a slow disc read.
 */
static mutex_t sDmaLock = RECURSIVE_MUTEX_INITIALIZER;   /* disc reads */
static mutex_t sCacheLock = RECURSIVE_MUTEX_INITIALIZER; /* asset cache */
static s32 DmaMgr_ReadFromDiscLocked(const VromEntry* seg, uintptr_t offset, void* ram, size_t size);

/* Disc sector of the file behind a VROM address, for ordering reads; ~0 if unknown. */
u32 DmaMgr_DiscSector(uintptr_t vrom) {
    const VromEntry* seg = find_segment(vrom);
    const DcDiscFile* f = (seg != NULL && sDiscIndex != NULL) ? DcDisc_Find(seg->name, ".bin") : NULL;

    return (f != NULL) ? f->sector : 0xFFFFFFFFu;
}

/* Size of assets_dc/<name><suffix> from the index, or -1. */
static s32 DcDisc_FileSize(const char* name, const char* suffix) {
    const DcDiscFile* f = (sDiscIndex != NULL) ? DcDisc_Find(name, suffix) : NULL;

    return (f != NULL) ? (s32)f->size : -1;
}

void DcFs_Probe(void) {
    static const char* roots[] = { "/pc", "/cd" };
    char path[64];
    int i;

    for (i = 0; i < 2; i++) {
        FILE* f;
        snprintf(path, sizeof(path), "%s/assets_dc/link_animetion.bin", roots[i]);
        printf("assets: %s ... ", roots[i]);
        f = fopen(path, "rb");
        if (f) {
            fclose(f);
            gDcFsRoot = roots[i];
            printf("found\n");
            if (strcmp(gDcFsRoot, "/cd") == 0) {
                DcDisc_BuildIndex();
            }
            return;
        }
        printf("not found\n");
    }
    printf("assets: assets_dc/ not found on /pc or /cd, halting\n");
    for (;;) {
        thd_sleep(1000);
    }
}

void AudioDebug_VerifySetup(void) {
    printf("=== AUDIO DEBUG ===\n");

    // Verify font table
    u16 offset0 = ((u16*)gSequenceFontTable)[0];
    u16 offset1 = ((u16*)gSequenceFontTable)[1];
    u8 numFonts0 = gSequenceFontTable[offset0];
    u8 fontId0 = gSequenceFontTable[offset0 + 1];
    printf("FontTable: seq0 offset=0x%04X numFonts=%d firstFont=0x%02X\n",
           offset0, numFonts0, fontId0);
    printf("FontTable: seq1 offset=0x%04X numFonts=%d firstFont=0x%02X\n",
           offset1, gSequenceFontTable[offset1], gSequenceFontTable[offset1 + 1]);

    // Verify audio bins exist
    const char* bins[] = { "Audiobank", "Audioseq", "Audiotable" };
    int i;
    for (i = 0; i < 3; i++) {
        char path[256];
        snprintf(path, sizeof(path), "%s/assets_dc/%s.bin", gDcFsRoot, bins[i]);

        FILE* f = fopen(path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fclose(f);
            printf("Audio bin: %s OK (%ld bytes)\n", path, sz);
        } else {
            printf("Audio bin: %s MISSING!\n", path);
        }
    }
    printf("=== END AUDIO DEBUG ===\n");
}
extern void flush_texture_cache_external(void);

// NOT Needed should verify. 
u64 gspF3DZEX2_NoN_PosLight_fifoTextStart[1] = {0};
u64 gspS2DEX2d_fifoTextStart[1] = {0};
u64 gspS2DEX2d_fifoDataStart[1] = {0};
s8 D_80009430 = 0;
vu8 gViConfigBlack = 0;
u8 gViConfigAdditionalScanLines = 0;
u32 gViConfigFeatures = 0;
f32 gViConfigXScale = 1.0f;
f32 gViConfigYScale = 1.0f;
u32 gViConfigMode = 0;
u8 gViConfigModeType = 0;
void ViConfig_UpdateVi(u32 black) {}
void ViConfig_UpdateBlack(void) {}

u64 rspbootTextStart[1] = {0};
u64 rspbootTextEnd[1] = {0};
u64 gspF3DZEX2_NoN_PosLight_fifoDataStart[1] = {0};

// RSP JPEG shit.
u64 njpgdspMainTextStart[1] = {0};
u64 njpgdspMainTextEnd[1] = {0};
u64 njpgdspMainDataStart[1] = {0};
u64 njpgdspMainDataEnd[1] = {0};

// Likely important  and need to sort out.
//Mtx D_01000000 = {0};  // billboardMtx

//u16 D_0F000000[1] = {0};
//u16 D_0E000000[1] = {0};
// Debug font - moji
u64 gMojiFontTLUTs[4][4] = {0};
u64 gMojiFontTex[1] = {0};


// build 
const char gBuildCreator[] = "PC Port";
const char gBuildDate[] = "2025";

// this and other dma shit is in z_std_dma.c which im not compiling need to properly sort it later to correctly reimplement here. 
u32 gDmaMgrVerbose = 0;
size_t gDmaMgrDmaBuffSize = 0x2000;


// Math library
float __libm_qnan_f = 0.0f;
float qNaN0x10000 = NAN;

// OS variables
void* osRomBase = (void*)0x10000000;
s32 osResetType = 0;
s32 osAppNMIBuffer[16] = {0};
s32 osTvType = 1;
u32 osMemSize = 0x800000;


// Cache management
void osWritebackDCache(void* vaddr, s32 size) {}
void osWritebackDCacheAll(void) {}
void osInvalDCache(void* vaddr, size_t size) {}
void osInvalICache(void* vaddr, size_t size) {}

// Interrupt management  
OSIntMask __osDisableInt(void) { return 0; }
void __osRestoreInt(OSIntMask mask) {}

// Thread management (low-level only)
void __osEnqueueThread(OSThread** queue, OSThread* thread) {}
void __osEnqueueAndYield(OSThread** queue) {}
OSThread* __osPopThread(OSThread** queue) { return NULL; }
void __osDispatchThread(void) {}
void __osCleanupThread(void) {}

// Timer/counter
u32 osGetCount(void) {
    /* The N64 CPU counter runs at 46.875 MHz (OS_CPU_COUNTER), i.e. 46.875 = 3000/64 ticks
       per microsecond. (oot-dc used 3/64, 1000x slow, which stretches every osGetTime-based
       wait -- MM's 2 s flash-save wait never finished.) */
    return (u32)(timer_us_gettime64() * 3000 / 64);
}

/* Full 64-bit OSTime from the Dreamcast clock. libultra's osGetTime extends the 32-bit
   count with timer-interrupt bookkeeping that never runs here, so it would wrap every
   91.6 s; src/libultra/os/gettime.c is not built (pc_tools/dc_objects.py). */
OSTime osGetTime(void) {
    return (OSTime)(timer_us_gettime64() * 3000 / 64);
}
void __osSetCompare(u32 value) {}

// FPU control
u32 __osGetFpcCsr(void) { return 0; }
u32 __osSetFpcCsr(u32 value) { return 0; }

// Status register
u32 __osGetSR(void) { return 0; }
void __osSetSR(u32 value) {}

// Watch register
void __osSetWatchLo(u32 value) {}

// Cause register
u32 __osGetCause(void) { return 0; }

// Exception handling
u32 __osExceptionPreamble[1] = {0};


// Hardware interrupt table
__osHwInt __osHwIntTable[32] = {0};

// TLB
u32 __osProbeTLB(void* vaddr) { return 0; }
void osUnmapTLBAll(void) {}
void osMapTLBRdb(void) {}

// PI globals
OSPiHandle* gCartHandle = NULL;
OSMesgQueue gPiMgrCmdQueue = {0};

// N64 interrupt mask control - controls which hardware interrupts are enabled
u32 osSetIntMask(u32 mask) { return 0; }



// Debug printing stub to avoid spam. 
void osSyncPrintf(const char* fmt, ...) {
#if 1
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
#endif
}




// gVromTable is auto-generated in ascending vrom_start order with no
// overlapping ranges, so the segment containing `vrom` is the rightmost
// entry whose vrom_start <= vrom (then bounds-checked against vrom_end).
// Binary search: O(log n) over the ~1500 entries, run on every simulated DMA.
static int gVromCount = -1;

static const VromEntry* find_segment(uintptr_t vrom) {
    if (gVromCount < 0) {
        int n = 0;
        while (gVromTable[n].name != NULL) {
            n++;
        }
        gVromCount = n;
    }

    // Upper-bound: lo lands on the first entry with vrom_start > vrom.
    int lo = 0;
    int hi = gVromCount;
    while (lo < hi) {
        int mid = (lo + hi) >> 1;
        if (gVromTable[mid].vrom_start <= vrom) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    if (lo == 0) {
        return NULL;
    }
    const VromEntry* cand = &gVromTable[lo - 1];
    if (vrom < cand->vrom_end) {
        return cand;
    }
    /* VROM falls in the romalign padding between cand's (DC-size) end and the
       next segment's start. N64 hardware just DMAs those ROM bytes (e.g.
       z_message.c textboxBackgroundIdx*0x900 indexing past the two textures
       in message_texture_static). Charge the read to cand; the reader short-
       reads the .bin and zero-fills the rest. */
    if (lo < gVromCount && vrom < gVromTable[lo].vrom_start) {
        return cand;
    }
    return NULL;
}

//extern u8 _link_animetionSegmentRomStart[];
//extern u8 _link_animetionSegmentRomEnd[];

/* The old one-file read cache. Only the stdio fallback path (dcload /pc, or a name
   missing from the disc index) reaches it now, so it is allocated on first use
   instead of pinning 128 KB of RAM. */
static char* dmaFileBuf = NULL;

char lastFn[256] = { 0 };

/*
 * Files kept whole in RAM because the game reads them in small pieces all the time
 * (Link's animations every frame, the font and button-label textures, message text).
 * MM version: sized from the actual files instead of oot-dc's fixed OoT sizes, and
 * matched by exact segment name.
 */
typedef struct {
    const char* name;
    u8* data;
    size_t size;  /* bytes of the file (unpacked size when packed) */
    u8 packed;    /* data is a pc_tools/dc_pack_anim.py "LAZ1" blob */
} DcResident;

static DcResident sResident[] = {
    { "link_animetion", NULL, 0 },
    { "do_action_static", NULL, 0 },
    { "nes_font_static", NULL, 0 },
    { "message_static", NULL, 0 },
    { "message_data_static", NULL, 0 },
    /* Re-read on every scene change (about 0.5 s of disc per load); kept LZ4-packed
       (<name>.lzc, pc_tools/dc_pack_lzc.py), so they cost about 440 KB of RAM. */
    { "gameplay_keep", NULL, 0 },
    { "object_link_child", NULL, 0 },
    { "parameter_static", NULL, 0 },
};

static long DcResident_FileSize(const char* name) {
    char path[256];
    FILE* f;
    long size;
    s32 discSize = DcDisc_FileSize(name, ".bin");

    if (discSize > 0) {
        return discSize;
    }
    snprintf(path, sizeof(path), "%s/assets_dc/%s.bin", gDcFsRoot, name);
    f = fopen(path, "rb");
    if (f == NULL) {
        return -1;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fclose(f);
    return size;
}

/*
 * Packed resident files (link_animetion.daz): independent 8 KB blocks of frame-delta,
 * byte-plane, raw-deflate data (format in pc_tools/dc_pack_anim.py). Blocks inflate on
 * demand into a small LRU cache; Link's animation reads stay inside one block for many
 * frames, so a miss (about 1 ms) is rare.
 */
#include "dreamcast/dc_inflate.h"

#define DCANIM_SLOTS 8 /* Link blends several animations; 4 slots re-inflated blocks within one action */
#define DCANIM_BLOCK_MAX 8192
static u8 __attribute__((aligned(32))) sDcAnimCache[DCANIM_SLOTS][DCANIM_BLOCK_MAX];
static u8 sDcAnimPlanes[DCANIM_BLOCK_MAX];
static s32 sDcAnimTag[DCANIM_SLOTS] = { -1, -1, -1, -1 };
static u32 sDcAnimUse[DCANIM_SLOTS];
static u32 sDcAnimClock;
static u32 sDcAnimMisses;
static mutex_t sDcAnimLock = RECURSIVE_MUTEX_INITIALIZER;

static int DcAnim_Load(DcResident* r, const char* name) {
    s32 size = DcDisc_FileSize(name, ".daz");
    u8* blob;
    u32* h;

    if (size <= 20 || (blob = memalign(32, (size + 31) & ~31)) == NULL) {
        return 0;
    }
    h = (u32*)blob;
    if (!DcDisc_Read(name, ".daz", 0, blob, size) || memcmp(blob, "LAZ1", 4) != 0 || h[2] > DCANIM_BLOCK_MAX ||
        20 + (h[3] + 1) * 4 > (u32)size) {
        free(blob);
        return 0;
    }
    r->data = blob;
    r->size = h[1];
    r->packed = 1;
    printf("Resident: %s %u bytes packed into %ld\n", name, (unsigned)h[1], (long)size);
    return 1;
}

/* Returns the unpacked block, or NULL if it is corrupt. Caller holds sDcAnimLock. */
static const u8* DcAnim_Block(const DcResident* r, u32 block, u32* outSize) {
    const u32* h = (const u32*)r->data;
    u32 rawSize = h[1], blockSize = h[2], numBlocks = h[3], frameHalves = h[4];
    const u32* offs = h + 5;
    const u8* streams = (const u8*)(offs + numBlocks + 1);
    u32 size, nh, i;
    s32 slot = 0;
    u16* out;

    if (block >= numBlocks) {
        return NULL;
    }
    size = (block + 1) * blockSize <= rawSize ? blockSize : rawSize - block * blockSize;
    *outSize = size;
    sDcAnimClock++;
    for (i = 0; i < DCANIM_SLOTS; i++) {
        if (sDcAnimTag[i] == (s32)block) {
            sDcAnimUse[i] = sDcAnimClock;
            return sDcAnimCache[i];
        }
        if (sDcAnimUse[i] < sDcAnimUse[slot]) {
            slot = i;
        }
    }
    sDcAnimTag[slot] = -1;
    if (DcInflate(streams + offs[block], offs[block + 1] - offs[block], sDcAnimPlanes, size) != size) {
        printf("Resident: packed block %u is corrupt\n", (unsigned)block);
        return NULL;
    }
    nh = size / 2;
    out = (u16*)sDcAnimCache[slot];
    for (i = 0; i < nh; i++) {
        out[i] = sDcAnimPlanes[i] | (sDcAnimPlanes[nh + i] << 8);
    }
    for (i = frameHalves; i < nh; i++) {
        out[i] += out[i - frameHalves];
    }
    sDcAnimTag[slot] = block;
    sDcAnimUse[slot] = sDcAnimClock;
    sDcAnimMisses++;
    return sDcAnimCache[slot];
}

/* Copy [offset, offset + size) of a packed resident file, zero-filling past its end. */
static void DcAnim_Read(const DcResident* r, u32 offset, u8* dst, u32 size) {
    u32 blockSize = ((const u32*)r->data)[2];

    mutex_lock(&sDcAnimLock);
    while (size > 0) {
        u32 block = offset / blockSize, within = offset % blockSize, bsize = 0, take;
        const u8* src = (offset < r->size) ? DcAnim_Block(r, block, &bsize) : NULL;

        if (src == NULL || within >= bsize) {
            memset(dst, 0, size);
            break;
        }
        take = bsize - within;
        if (take > size) {
            take = size;
        }
        memcpy(dst, src + within, take);
        dst += take;
        offset += take;
        size -= take;
    }
    mutex_unlock(&sDcAnimLock);
}

/*
 * Chunked-LZ4 resident files (<name>.lzc from pc_tools/dc_pack_lzc.py): "LZC1", raw size,
 * chunk size, chunk count, chunk offsets, LZ4 blocks. A read decodes only the chunks it
 * touches, straight into the destination when it covers a whole chunk.
 */
#include "dreamcast/dc_lz4.h"


static int DcLzc_Load(DcResident* r, const char* name) {
    s32 size = DcDisc_FileSize(name, ".lzc");
    u8* blob;
    u32* h;

    if (size <= 16 || (blob = memalign(32, (size + 31) & ~31)) == NULL) {
        return 0;
    }
    h = (u32*)blob;
    if (!DcDisc_Read(name, ".lzc", 0, blob, size) || memcmp(blob, "LZC1", 4) != 0 || h[2] > DCLZC_CHUNK_MAX ||
        16 + (h[3] + 1) * 4 > (u32)size) {
        free(blob);
        return 0;
    }
    r->data = blob;
    r->size = h[1];
    r->packed = 2;
    printf("Resident: %s %u bytes packed into %ld\n", name, (unsigned)h[1], (long)size);
    return 1;
}

static void DcLzc_Read(const DcResident* r, u32 offset, u8* dst, u32 size) {
    const u32* h = (const u32*)r->data;
    u32 rawSize = h[1], chunk = h[2], numChunks = h[3];
    const u32* offs = h + 4;
    const u8* streams = (const u8*)(offs + numChunks + 1);

    while (size > 0) {
        u32 c = offset / chunk, within = offset % chunk, csize, take;

        if (offset >= rawSize || c >= numChunks) {
            memset(dst, 0, size);
            return;
        }
        csize = ((c + 1) * chunk <= rawSize) ? chunk : rawSize - c * chunk;
        take = csize - within;
        if (take > size) {
            take = size;
        }
        if (within == 0 && take == csize) {
            if (DcLz4_Decompress(streams + offs[c], offs[c + 1] - offs[c], dst, csize) != csize) {
                printf("Resident: %s chunk %u is corrupt\n", r->name, (unsigned)c);
                memset(dst, 0, csize);
            }
        } else {
            mutex_lock(&sDcLzcLock);
            if (DcLz4_Decompress(streams + offs[c], offs[c + 1] - offs[c], sDcLzcBounce, csize) != csize) {
                printf("Resident: %s chunk %u is corrupt\n", r->name, (unsigned)c);
                memset(sDcLzcBounce, 0, csize);
            }
            memcpy(dst, sDcLzcBounce + within, take);
            mutex_unlock(&sDcLzcLock);
        }
        dst += take;
        offset += take;
        size -= take;
    }
}

static void DcResident_LoadAll(void) {
    u32 i;

    for (i = 0; i < sizeof(sResident) / sizeof(sResident[0]); i++) {
        DC_DIAG_STAGE("loading %s", sResident[i].name);
        DcResident* r = &sResident[i];
        long size;

        if (DcAnim_Load(r, r->name) || DcLzc_Load(r, r->name)) {
            continue;
        }
        size = DcResident_FileSize(r->name);

        if (size <= 0) {
            printf("Resident: %s.bin missing, read from disc instead\n", r->name);
            continue;
        }
        r->data = memalign(32, (size + 31) & ~31);
        if (r->data == NULL) {
            printf("Resident: no RAM for %s (%ld bytes), read from disc instead\n", r->name, size);
            continue;
        }
        if (!DcDisc_Read(r->name, ".bin", 0, r->data, size)) {
            char path[256];
            FILE* f;

            snprintf(path, sizeof(path), "%s/assets_dc/%s.bin", gDcFsRoot, r->name);
            f = fopen(path, "rb");
            if (f == NULL || fread(r->data, 1, size, f) != (size_t)size) {
                printf("Resident: reading %s failed\n", r->name);
                if (f != NULL) {
                    fclose(f);
                }
                free(r->data);
                r->data = NULL;
                continue;
            }
            fclose(f);
        }
        r->size = size;
        printf("Resident: %s %ld bytes\n", r->name, size);
    }
}

static const DcResident* DcResident_Find(const char* name) {
    u32 i;

    for (i = 0; i < sizeof(sResident) / sizeof(sResident[0]); i++) {
        if (sResident[i].data != NULL && strcmp(sResident[i].name, name) == 0) {
            return &sResident[i];
        }
    }
    return NULL;
}

static void PauseCache_Load(void);
#ifdef PAUSECACHE_SELFTEST
static void PauseCache_SelfTest(void);
#endif

void DmaMgr_LoadAll(void) {
    DcResident_LoadAll();
    PauseCache_Load();
#ifdef PAUSECACHE_SELFTEST
    PauseCache_SelfTest();
#endif
}

/*
 * Pause-menu asset cache (assets_dc/pausecache.bin, built by tools/mk_pausecache.py).
 * Opening the pause menu DMAs ~700 KB of icon textures from the disc, which is a
 * multi-second stall on a real drive. The packed blob (~320 KB, LZ4) stays resident
 * and those requests are inflated from RAM instead. Files the menu reads in small
 * pieces (floor maps, area names, single HUD item icons) are stored as independent
 * 2-4 KB blocks, so a slice only inflates the blocks it touches. Anything not in the blob falls back to the disc.
 */
typedef struct {
    char name[28];
    u32 rawSize;     /* bytes cached, from the start of the file */
    u32 fileSize;    /* whole file; > rawSize when only the start is cached */
    u32 chunkSize;   /* raw bytes per LZ4 block; == rawSize for single-block entries */
    u32 tableOffset; /* (numChunks + 1) u32 block offsets from the blob start */
} PauseCacheEntry;

#define PAUSECACHE_BOUNCE_SIZE 4096
static u8 __attribute__((aligned(32))) sPauseCacheBounce[PAUSECACHE_BOUNCE_SIZE];

static u8* sPauseCache = NULL;
static u32 sPauseCacheCount = 0;

static void PauseCache_Load(void) {
    char path[256];
    FILE* f;
    long size = DcDisc_FileSize("pausecache", ".bin");

    if (size > 0 && (sPauseCache = memalign(32, size)) != NULL) {
        if (DcDisc_Read("pausecache", ".bin", 0, sPauseCache, size) && memcmp(sPauseCache, "PCH3", 4) == 0) {
            sPauseCacheCount = ((u32*)sPauseCache)[1];
            printf("PAUSECACHE: %u entries, %ld bytes resident\n", (unsigned)sPauseCacheCount, size);
            return;
        }
        free(sPauseCache);
        sPauseCache = NULL;
    }

    snprintf(path, sizeof(path), "%s/assets_dc/pausecache.bin", gDcFsRoot);
    f = fopen(path, "rb");
    if (f == NULL) {
        printf("PAUSECACHE: %s missing, pause assets will load from disc\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    sPauseCache = memalign(32, size);
    if (sPauseCache == NULL || fread(sPauseCache, 1, size, f) != (size_t)size ||
        memcmp(sPauseCache, "PCH3", 4) != 0) {
        printf("PAUSECACHE: load failed (%ld bytes)\n", size);
        free(sPauseCache);
        sPauseCache = NULL;
        fclose(f);
        return;
    }
    fclose(f);
    sPauseCacheCount = ((u32*)sPauseCache)[1];
    printf("PAUSECACHE: %u entries, %ld bytes resident\n", (unsigned)sPauseCacheCount, size);
}

/* LZ4 block decoder. Stops after outCap bytes (partial reads of a cached file are fine). */
static size_t PauseCache_Inflate(const u8* src, size_t srcSize, u8* dst, size_t outCap) {
    const u8* srcEnd = src + srcSize;
    u8* dstStart = dst;
    u8* dstEnd = dst + outCap;

    while (src < srcEnd) {
        u32 token = *src++;
        size_t lit = token >> 4;
        size_t mlen = token & 15;
        size_t off;

        if (lit == 15) {
            u32 b;
            do {
                b = *src++;
                lit += b;
            } while (b == 255);
        }
        if (lit > (size_t)(dstEnd - dst)) {
            memcpy(dst, src, dstEnd - dst);
            return outCap;
        }
        memcpy(dst, src, lit);
        dst += lit;
        src += lit;
        if (src >= srcEnd) {
            break;
        }
        off = src[0] | (src[1] << 8);
        src += 2;
        if (mlen == 15) {
            u32 b;
            do {
                b = *src++;
                mlen += b;
            } while (b == 255);
        }
        mlen += 4;
        if (mlen > (size_t)(dstEnd - dst)) {
            mlen = dstEnd - dst;
        }
        {
            const u8* ref = dst - off;
            while (mlen--) {
                *dst++ = *ref++;
            }
        }
        if (dst >= dstEnd) {
            return outCap;
        }
    }
    return dst - dstStart;
}

/* Returns 1 if the request was served from the cache. */
static int PauseCache_Read(const char* name, uintptr_t offset, void* ram, size_t size) {
    const PauseCacheEntry* e = (const PauseCacheEntry*)(sPauseCache + 8);
    u32 i;

#ifdef DC_PAUSE_OPT_OFF
    return 0;
#endif
    if (sPauseCache == NULL) {
        return 0;
    }
    for (i = 0; i < sPauseCacheCount; i++, e++) {
        if (strncmp(e->name, name, sizeof(e->name)) == 0) {
            const u32* table = (const u32*)(sPauseCache + e->tableOffset);
            size_t end = (offset + size < e->fileSize) ? offset + size : e->fileSize;
            size_t pos = offset;

            if ((offset >= e->fileSize) || (end > e->rawSize)) {
                /* past the file, or past the cached part of it: the disc path handles it */
                return 0;
            }
            if ((offset % e->chunkSize != 0) && (e->chunkSize > PAUSECACHE_BOUNCE_SIZE)) {
                /* a slice starting mid-block of a big single-block entry: leave it to the disc */
                return 0;
            }
            while (pos < end) {
                u32 chunk = pos / e->chunkSize;
                size_t chunkStart = (size_t)chunk * e->chunkSize;
                size_t chunkRaw = (e->rawSize - chunkStart < e->chunkSize) ? e->rawSize - chunkStart : e->chunkSize;
                size_t take = ((chunkStart + chunkRaw < end) ? chunkStart + chunkRaw : end) - pos;
                const u8* src = sPauseCache + table[chunk];
                size_t srcSize = table[chunk + 1] - table[chunk];
                u8* dst = (u8*)ram + (pos - offset);

                if (pos == chunkStart) {
                    /* block starts at the cursor: inflate straight into the destination */
                    if (PauseCache_Inflate(src, srcSize, dst, take) != take) {
                        printf("PAUSECACHE: %s block %u inflate failed\n", name, (unsigned)chunk);
                        return 0;
                    }
                } else {
                    if (PauseCache_Inflate(src, srcSize, sPauseCacheBounce, chunkRaw) != chunkRaw) {
                        printf("PAUSECACHE: %s block %u inflate failed\n", name, (unsigned)chunk);
                        return 0;
                    }
                    memcpy(dst, sPauseCacheBounce + (pos - chunkStart), take);
                }
                pos += take;
            }
            if (offset + size > end) {
                /* VROM span is larger than the file: zero the tail like the file path does */
                memset((u8*)ram + (end - offset), 0, offset + size - end);
            }
            return 1;
        }
    }
    return 0;
}

#ifdef PAUSECACHE_SELFTEST
/* Boot-time check: every cached entry must inflate to exactly the bytes on the disc. */
static void PauseCache_SelfTest(void) {
    const PauseCacheEntry* e = (const PauseCacheEntry*)(sPauseCache + 8);
    u32 i;

    for (i = 0; i < sPauseCacheCount; i++, e++) {
        char path[256];
        /* the self-test checks the cached range only */
        FILE* f;
        u8* ref = memalign(32, e->rawSize);
        u8* got = memalign(32, e->rawSize);
        int ok = 0;

        snprintf(path, sizeof(path), "%s/assets_dc/%.28s.bin", gDcFsRoot, e->name);
        f = fopen(path, "rb");
        if (f != NULL && ref != NULL && got != NULL) {
            fread(ref, 1, e->rawSize, f);
            ok = PauseCache_Read(e->name, 0, got, e->rawSize) && memcmp(ref, got, e->rawSize) == 0;
            if (ok && e->chunkSize < e->rawSize) {
                /* slices like the pause menu's: odd offsets/sizes spanning block edges */
                static const u32 sSlices[][2] = { { 0x1FE0, 2040 }, { 0x27D8, 2040 }, { 0x9000, 2560 },
                                                  { 1, 5000 },      { 2047, 2 },      { 4095, 4098 } };
                u32 s;

                for (s = 0; s < sizeof(sSlices) / sizeof(sSlices[0]) && ok; s++) {
                    u32 off = sSlices[s][0];
                    u32 len = sSlices[s][1];

                    if (off + len > e->rawSize) {
                        continue;
                    }
                    memset(got, 0xAA, len);
                    ok = PauseCache_Read(e->name, off, got, len) && memcmp(ref + off, got, len) == 0;
                }
            }
        }
        printf("PAUSECACHE SELFTEST: %-28s %s\n", e->name, ok ? "OK" : "MISMATCH");
        if (f != NULL) {
            fclose(f);
        }
        free(ref);
        free(got);
    }
}
#endif

/* Copy from a RAM-resident segment image, zero-filling any part of the request
   that lies past the image (VROM alignment-gap reads, see find_segment). */
static void dma_copy_clamped(void* ram, const void* buf, size_t bufsize, uintptr_t offset, size_t size) {
    if (offset >= bufsize) {
        memset(ram, 0, size);
        return;
    }
    if (offset + size > bufsize) {
        size_t avail = bufsize - offset;
        memcpy(ram, (const u8*)buf + offset, avail);
        memset((u8*)ram + avail, 0, size - avail);
        return;
    }
    memcpy(ram, (const u8*)buf + offset, size);
}

#ifdef DC_PERF_HUD
/*
 * On-screen stall readout for real hardware (build with EXTRA_CFLAGS=-DDC_PERF_HUD).
 * Times every DMA (disc read) and every frame; the HUD shows the most recent frame
 * that took >= 150 ms and how much of it was spent in DMAs, plus the slowest one.
 */
#include "libu64/gfxprint.h"

typedef struct {
    u32 frameMs;
    u32 dmaMs;
    u32 calls;
    u32 kbytes;
    u32 slowMs;
    char slowName[24];
    u32 stampMs;
} DcPerfSnap;

static u64 sHudFrameStartUs = 0;
static u32 sHudFrameNo = 0;
extern u8 gDcPerfHudShow;
static u64 gDcLastOpenUs = 0;
static u64 sHudDmaUs = 0;
static u32 sHudDmaCalls = 0;
static u32 sHudDmaBytes = 0;
static u64 sHudSlowUs = 0;
static const char* sHudSlowName = "";
static DcPerfSnap sHudLastLong;
static DcPerfSnap sHudWorst;

static s32 DmaMgr_DmaRomToRamImpl(uintptr_t rom, void* ram, size_t size);

static s32 DmaMgr_DmaRomToRamUnlocked(uintptr_t rom, void* ram, size_t size) {
    u64 t0 = timer_us_gettime64();
    gDcLastOpenUs = 0;
    s32 ret = DmaMgr_DmaRomToRamImpl(rom, ram, size);
    u64 dt = timer_us_gettime64() - t0;
    const VromEntry* seg = find_segment(rom);

#ifdef DC_PERF_HUD_PRINT /* serial lines cost ~7 ms each: only when asked for */
    if (dt >= 5000) {
        printf("DMATIME %s off=0x%X size=%u %ums open=%ums dst%%32=%u tid=%d\n", (seg != NULL) ? seg->name : "?",
               (unsigned)(rom - (seg ? seg->vrom_start : 0)), (unsigned)size, (unsigned)(dt / 1000),
               (unsigned)(gDcLastOpenUs / 1000), (unsigned)((uintptr_t)ram & 31), (int)thd_get_current()->tid);
    }
#endif
#ifdef DC_DMA_LOG /* test only: every read, to count what a room change reads */
    printf("DMALOG f%u %s off=0x%X size=%u %uus tid=%d\n", (unsigned)sHudFrameNo, (seg != NULL) ? seg->name : "?",
           (unsigned)(rom - (seg ? seg->vrom_start : 0)), (unsigned)size, (unsigned)dt, (int)thd_get_current()->tid);
#endif
    sHudDmaUs += dt;
    sHudDmaCalls++;
    sHudDmaBytes += size;
    if (dt > sHudSlowUs) {
        sHudSlowUs = dt;
        sHudSlowName = (seg != NULL) ? seg->name : "?";
    }
    return ret;
}

/* Called once per frame, before the frame's display list is processed. */
#ifdef DC_HEAP_LOW
u32 gDcHeapLowKB = 0xFFFFFFFFu;
#endif
void DcPerfHud_FrameBoundary(void) {
    u64 now = timer_us_gettime64();

    if (sHudFrameStartUs != 0) {
        DcPerfSnap s;

        s.frameMs = (u32)((now - sHudFrameStartUs) / 1000);
        s.dmaMs = (u32)(sHudDmaUs / 1000);
        s.calls = sHudDmaCalls;
        s.kbytes = sHudDmaBytes / 1024;
        s.slowMs = (u32)(sHudSlowUs / 1000);
        snprintf(s.slowName, sizeof(s.slowName), "%s", sHudSlowName);
        s.stampMs = (u32)(now / 1000);
        if (s.frameMs >= 150) {
            sHudLastLong = s;
#ifdef DC_PERF_HUD_PRINT
            printf("TL long frame %ums (disc %ums, %u reads) ended at %ums\n", s.frameMs, s.dmaMs, s.calls, s.stampMs);
#endif
        }
        if (s.frameMs >= sHudWorst.frameMs) {
            sHudWorst = s;
        }
    }
    sHudDmaUs = 0;
    sHudDmaCalls = 0;
    sHudDmaBytes = 0;
    sHudSlowUs = 0;
    sHudSlowName = "";
    sHudFrameStartUs = now;
    sHudFrameNo++;
    gDcPerfHudShow = 0;
}

static void DcPerfHud_PrintSnap(GfxPrint* printer, s32 row, const char* label, const DcPerfSnap* s, u32 nowMs) {
    GfxPrint_SetPos(printer, 2, row);
    GfxPrint_Printf(printer, "%s %ums  %us ago", label, s->frameMs, (nowMs - s->stampMs) / 1000);
    GfxPrint_SetPos(printer, 3, row + 1);
    GfxPrint_Printf(printer, "DISC %ums %u reads %uKB", s->dmaMs, s->calls, s->kbytes);
    GfxPrint_SetPos(printer, 3, row + 2);
    GfxPrint_Printf(printer, "MAX %ums %s", s->slowMs, s->slowName);
}

/* Set by Play_Update while the pause menu is open; cleared every frame. */
u8 gDcPerfHudShow = 0;

/* For the pause-screen debug block (-DDC_DEBUG_INFO): the most recent frame of 150 ms or more
   (worst = 0) or the slowest since boot (worst = 1): frame and disc ms, slowest file read in
   it, seconds since. Returns 0 when there is none yet. */
int DcPerfHud_GetSnap(int worst, u32* frameMs, u32* dmaMs, const char** slowName, u32* agoS) {
    const DcPerfSnap* s = worst ? &sHudWorst : &sHudLastLong;

    if (s->frameMs == 0) return 0;
    *frameMs = s->frameMs;
    *dmaMs = s->dmaMs;
    *slowName = s->slowName;
    *agoS = (u32)(timer_us_gettime64() / 1000000) - s->stampMs / 1000;
    return 1;
}

void DcPerfHud_Draw(GfxPrint* printer) {
#ifdef DC_PERF_HUD_FULL
    /* full readout, always on (used with the Flycast harness) */
    u32 nowMs = (u32)(timer_us_gettime64() / 1000);

    GfxPrint_SetColor(printer, 255, 255, 0, 255);
    if (sHudLastLong.frameMs != 0) {
        DcPerfHud_PrintSnap(printer, 2, "LAST", &sHudLastLong, nowMs);
    }
    if (sHudWorst.frameMs != 0) {
        DcPerfHud_PrintSnap(printer, 6, "WORST", &sHudWorst, nowMs);
    }
#else
    /* Player builds: three short lines in the bottom-right corner, pause menu only.
         L <frame ms>/<disc ms>   most recent frame >= 150 ms
         W <frame ms>/<disc ms>   worst frame since boot
         <slowest file in L>                                     */
    if (!gDcPerfHudShow) {
        return;
    }
    GfxPrint_SetColor(printer, 255, 255, 120, 170);
    if (sHudLastLong.frameMs != 0) {
        GfxPrint_SetPos(printer, 29, 26);
        GfxPrint_Printf(printer, "L%5u/%u", sHudLastLong.frameMs, sHudLastLong.dmaMs);
        GfxPrint_SetPos(printer, 29, 28);
        GfxPrint_Printf(printer, "%.10s", sHudLastLong.slowName);
    }
    if (sHudWorst.frameMs != 0) {
        GfxPrint_SetPos(printer, 29, 27);
        GfxPrint_Printf(printer, "W%5u/%u", sHudWorst.frameMs, sHudWorst.dmaMs);
    }
#endif
}


/*
 * Room file cache. Room files are read on the background loader when Link crosses into a
 * room, and the room is not drawn until its file lands; on a CD-R each read is a seek of a
 * few hundred ms, so rooms swapped back and forth (Woods of Mystery) kept going blank and
 * any game-thread read waited behind them. Room files are small (a scene's rooms are
 * typically 30-150 KB packed), so the packed .lzd (or the .bin when there is none) of each
 * room read is kept in RAM (96 KB, least recently used dropped first, only while 256 KB of
 * RAM stays free), and once a room of a scene
 * has landed the scene's other rooms are read ahead while the loader is idle. Emptied when
 * a game state ends (scene change), when RAM is needed most.
 */
u32 gDcRoomCacheHits, gDcRoomCacheMisses, gDcRoomCachePrefetched;
#ifndef DC_NO_ROOM_CACHE
#define ROOMCACHE_MAX 24
#define ROOMCACHE_BUDGET (96 * 1024)
#define ROOMCACHE_RAM_FLOOR (256 * 1024) /* never take free RAM (as the HEAP line counts it) below this;
                                             the game's own low is about 387 KB */
typedef struct {
    const char* name; /* segment name (static string) */
    u8* data;
    u32 bytes;        /* allocated */
    u32 rawSize;      /* the .bin's size */
    u32 lastUse;
    u8 packed;
} DcRoomEnt;
static DcRoomEnt sRoomCache[ROOMCACHE_MAX];
static u32 sRoomCacheBytes = 0, sRoomCacheTick = 0;
static mutex_t sRoomCacheLock = RECURSIVE_MUTEX_INITIALIZER;
static uintptr_t sRoomPrefetch[32];
static volatile u32 sRoomPrefetchN = 0, sRoomPrefetchAt = 0;
static volatile int sRoomPrefetchBusy = 0;
static const void* sRoomPrefetchList = NULL;

static const VromEntry* find_segment(uintptr_t vrom);

static int DcRoomCache_IsRoom(const char* name) {
    return strstr(name, "_room_") != NULL;
}

static u32 DcRoomCache_FreeRam(void) {
    extern void* sbrk(intptr_t);
    struct mallinfo mi = mallinfo();
    u32 top = (u32)(uintptr_t)sbrk(0);

    u32 room = 0x8D000000u - 0x10000u - top; /* the top 64 KB is the stack's */

    return (u32)mi.fordblks + (room > 0x01000000u ? 0 : room);
}

/* Copies [offset, offset + size) of the cached file into ram. Returns 1 on a hit. */
static int DcRoomCache_Read(const char* name, u32 offset, void* ram, u32 size) {
    int i;

    mutex_lock(&sRoomCacheLock);
    for (i = 0; i < ROOMCACHE_MAX; i++) {
        DcRoomEnt* e = &sRoomCache[i];

        if (e->data != NULL && e->name == name) {
            e->lastUse = ++sRoomCacheTick;
            if (e->packed) {
                DcResident r = { name, e->data, e->rawSize, 2 };

                DcLzc_Read(&r, offset, ram, size);
            } else {
                dma_copy_clamped(ram, e->data, e->rawSize, offset, size);
            }
            mutex_unlock(&sRoomCacheLock);
            return 1;
        }
    }
    mutex_unlock(&sRoomCacheLock);
    return 0;
}

static int DcRoomCache_Has(const char* name) {
    int i, hit = 0;

    mutex_lock(&sRoomCacheLock);
    for (i = 0; i < ROOMCACHE_MAX; i++) {
        if (sRoomCache[i].data != NULL && sRoomCache[i].name == name) hit = 1;
    }
    mutex_unlock(&sRoomCacheLock);
    return hit;
}

/* Reads the room file from disc into a new entry. evict = 0 (read-ahead) stops at the
   budget instead of dropping older rooms. Returns 1 if the file is now cached, 2 if it is
   too big to keep, 0 if it could not be kept (budget, RAM or a read error). */
static int DcRoomCache_Fill(const char* name, int evict) {
    const DcDiscFile* f;
    const DcDiscFile* z;
    const DcDiscFile* src;
    u32 bytes;
    u8* buf;
    int i, slot = -1, ok;

    if (sDiscIndex == NULL || (f = DcDisc_Find(name, ".bin")) == NULL || f->size == 0) {
        return 0;
    }
    z = DcDisc_Find(name, ".lzd");
    src = (z != NULL && z->size < f->size) ? z : f;
    bytes = (src->size + 2047) & ~2047u;
    if (bytes > ROOMCACHE_BUDGET / 2) {
        return 2; /* too big to keep: not an error for the read-ahead */
    }
    mutex_lock(&sRoomCacheLock);
    for (;;) {
        int lru = -1, empty = -1;

        for (i = 0; i < ROOMCACHE_MAX; i++) {
            if (sRoomCache[i].data == NULL) {
                if (empty < 0) empty = i;
            } else if (sRoomCache[i].data != (u8*)1 && /* not one being filled */
                       (lru < 0 || sRoomCache[i].lastUse < sRoomCache[lru].lastUse)) {
                lru = i;
            }
        }
        if (empty >= 0 && sRoomCacheBytes + bytes <= ROOMCACHE_BUDGET) {
            slot = empty;
            break;
        }
        if (!evict || lru < 0) {
            break;
        }
        free(sRoomCache[lru].data);
        sRoomCacheBytes -= sRoomCache[lru].bytes;
        sRoomCache[lru].data = NULL;
    }
    if (slot >= 0) {
        /* reserve the slot so another thread doesn't take it */
        sRoomCache[slot].data = (u8*)1;
        sRoomCache[slot].name = NULL;
        sRoomCache[slot].bytes = bytes;
        sRoomCacheBytes += bytes;
    }
    mutex_unlock(&sRoomCacheLock);
    if (slot < 0) {
        return 0;
    }
    buf = (DcRoomCache_FreeRam() >= ROOMCACHE_RAM_FLOOR + bytes) ? memalign(32, bytes) : NULL;
    ok = 0;
    if (buf != NULL) {
        mutex_lock(&sDmaLock);
        ok = (DcDisc_ReadRange(src->sector, 0, buf, bytes, bytes) == 0);
        mutex_unlock(&sDmaLock);
        if (ok && src == z) {
            const u32* h = (const u32*)buf;

            ok = (memcmp(buf, "LZC1", 4) == 0 && h[1] == f->size && h[2] != 0 && h[2] <= DCLZC_CHUNK_MAX &&
                  h[3] != 0 && (h[3] - 1) * h[2] < f->size && h[3] * h[2] >= f->size &&
                  16 + (h[3] + 1) * 4 + h[4 + h[3]] <= z->size);
        }
    }
    mutex_lock(&sRoomCacheLock);
    if (ok) {
        sRoomCache[slot].name = name;
        sRoomCache[slot].data = buf;
        sRoomCache[slot].rawSize = f->size;
        sRoomCache[slot].packed = (src == z);
        sRoomCache[slot].lastUse = ++sRoomCacheTick;
    } else {
        free(buf);
        sRoomCache[slot].data = NULL;
        sRoomCacheBytes -= bytes;
    }
    mutex_unlock(&sRoomCacheLock);
    return ok;
}

/* Game thread, when a room has landed: read the scene's other rooms ahead (once per scene). */
void DmaMgr_PrefetchRooms(const void* list, const uintptr_t* vromStarts, int stride, int count) {
    int i, j, n = 0;

    if (list == sRoomPrefetchList) {
        return;
    }
    mutex_lock(&sRoomCacheLock);
    sRoomPrefetchList = list;
    for (i = 0; i < count && n < 32; i++) {
        sRoomPrefetch[n++] = *(const uintptr_t*)((const u8*)vromStarts + i * stride);
    }
    /* in disc order: the scene's rooms sit together, so this is close to one sweep */
    for (i = 1; i < n; i++) {
        for (j = i; j > 0 && DmaMgr_DiscSector(sRoomPrefetch[j - 1]) > DmaMgr_DiscSector(sRoomPrefetch[j]); j--) {
            uintptr_t t = sRoomPrefetch[j];
            sRoomPrefetch[j] = sRoomPrefetch[j - 1];
            sRoomPrefetch[j - 1] = t;
        }
    }
    sRoomPrefetchAt = 0;
    sRoomPrefetchN = n;
    mutex_unlock(&sRoomCacheLock);
}

/* Background loader, when it has nothing queued: read one room ahead. Returns 1 if it did
   any work (call again), 0 when there is nothing left. */
static int DcRoomCache_PrefetchOne(void) {
    for (;;) {
        const VromEntry* seg;
        uintptr_t vrom;

        mutex_lock(&sRoomCacheLock);
        if (sRoomPrefetchAt >= sRoomPrefetchN) {
            mutex_unlock(&sRoomCacheLock);
            return 0;
        }
        vrom = sRoomPrefetch[sRoomPrefetchAt++];
        sRoomPrefetchBusy = 1;
        mutex_unlock(&sRoomCacheLock);
        seg = find_segment(vrom);
        if (seg != NULL && DcRoomCache_IsRoom(seg->name) && !DcRoomCache_Has(seg->name)) {
            int r = DcRoomCache_Fill(seg->name, 0);

            if (r == 1) {
                gDcRoomCachePrefetched++;
            } else if (r == 0) {
                mutex_lock(&sRoomCacheLock);
                sRoomPrefetchAt = sRoomPrefetchN; /* over budget or out of RAM: stop */
                mutex_unlock(&sRoomCacheLock);
            }
            sRoomPrefetchBusy = 0;
            return 1;
        }
        sRoomPrefetchBusy = 0;
    }
}

/* When a game state ends: drop the read-ahead list and every cached room. */
void DmaMgr_RoomCacheFlush(void) {
    int i;

    mutex_lock(&sRoomCacheLock);
    sRoomPrefetchN = 0;
    sRoomPrefetchAt = 0;
    sRoomPrefetchList = NULL;
    mutex_unlock(&sRoomCacheLock);
    while (sRoomPrefetchBusy) {
        thd_sleep(1);
    }
    mutex_lock(&sRoomCacheLock);
    for (i = 0; i < ROOMCACHE_MAX; i++) {
        if (sRoomCache[i].data != NULL && sRoomCache[i].data != (u8*)1) {
            free(sRoomCache[i].data);
            sRoomCache[i].data = NULL;
        }
    }
    sRoomCacheBytes = 0;
    for (i = 0; i < ROOMCACHE_MAX; i++) {
        if (sRoomCache[i].data == (u8*)1) sRoomCacheBytes += sRoomCache[i].bytes;
    }
    mutex_unlock(&sRoomCacheLock);
}
#else
void DmaMgr_PrefetchRooms(const void* list, const uintptr_t* vromStarts, int stride, int count) {
    (void)list; (void)vromStarts; (void)stride; (void)count;
}
void DmaMgr_RoomCacheFlush(void) {
}
#endif

static s32 DmaMgr_DmaRomToRamImpl(uintptr_t rom, void* ram, size_t size) {
#else
static s32 DmaMgr_DmaRomToRamUnlocked(uintptr_t rom, void* ram, size_t size) {
#endif
    const VromEntry* seg = find_segment(rom);
    if (!seg) {
        printf("DMA FAIL: No segment for VROM 0x%08X\n", (unsigned int)rom);
        memset(ram, 0, size);
        return -1;
    }
    uintptr_t offset = rom - seg->vrom_start;

    {
        const DcResident* r = DcResident_Find(seg->name);

        if (r != NULL) {
            if (r->packed == 2) {
                DcLzc_Read(r, offset, ram, size);
            } else if (r->packed) {
                DcAnim_Read(r, offset, ram, size);
            } else {
                dma_copy_clamped(ram, r->data, r->size, offset, size);
            }
            return 0;
        }
    }
    {
        int hit;

        mutex_lock(&sCacheLock);
        hit = PauseCache_Read(seg->name, offset, ram, size);
        mutex_unlock(&sCacheLock);
        if (hit) {
            return 0;
        }
    }
#ifndef DC_NO_ROOM_CACHE
    if (DcRoomCache_IsRoom(seg->name)) {
        if (DcRoomCache_Read(seg->name, offset, ram, size)) {
            gDcRoomCacheHits++;
            return 0;
        }
        gDcRoomCacheMisses++;
        if (DcRoomCache_Fill(seg->name, 1) == 1 && DcRoomCache_Read(seg->name, offset, ram, size)) {
            return 0;
        }
    }
#endif
    return DmaMgr_ReadFromDiscLocked(seg, offset, ram, size);
}

/* Disc read (direct, or the stdio fallback) under the disc lock: both paths use
   shared buffers (sDiscBounce, dmaFileBuf/lastFn). */
#ifdef DC_DIAG
/* the disc read in progress, for dc_diag.c's stall report */
volatile const char* gDcDiagDiscName;
volatile u64 gDcDiagDiscT0;
#endif
static s32 DmaMgr_ReadFromDiscImpl(const VromEntry* seg, uintptr_t offset, void* ram, size_t size);
/* One read. A short read (a CD-R the drive struggles with) is zero-filled and reported
   instead of passed off as complete, and the file cache never keeps it. (Retries with
   sleeps were tried and dropped: they only made a bad disc slower.) */
static size_t dc_read_retry(FILE** fp, const char* path, long off, void* dst, size_t n) {
    size_t got = 0;

    gDcDiscStdio++;
    if (*fp == NULL) {
        *fp = fopen(path, "rb");
    }
    if (*fp != NULL) {
        fseek(*fp, off, SEEK_SET);
        got = fread(dst, 1, n, *fp);
    }
    if (got < n) {
        gDcDiscShort++;
        memset((u8*)dst + got, 0, n - got);
    }
    return got;
}
static s32 DmaMgr_ReadFromDisc(const VromEntry* seg, uintptr_t offset, void* ram, size_t size) {
#ifdef DC_DIAG
    gDcDiagDiscT0 = timer_ms_gettime64();
    gDcDiagDiscName = seg->name;
    s32 r = DmaMgr_ReadFromDiscImpl(seg, offset, ram, size);
    gDcDiagDiscName = NULL;
    return r;
#else
    return DmaMgr_ReadFromDiscImpl(seg, offset, ram, size);
#endif
}
static s32 DmaMgr_ReadFromDiscImpl(const VromEntry* seg, uintptr_t offset, void* ram, size_t size) {
    char path[256];

    if (DcDisc_Read(seg->name, ".bin", offset, ram, size)) {
#ifdef DCDISC_VERIFY
        /* test builds: every direct read must match what stdio returns */
        {
            u8* ref = malloc(size);
            FILE* vf;

            snprintf(path, sizeof(path), "%s/assets_dc/%s.bin", gDcFsRoot, seg->name);
            vf = fopen(path, "rb");
            if (ref != NULL && vf != NULL) {
                size_t got;

                memset(ref, 0, size);
                fseek(vf, offset, SEEK_SET);
                got = fread(ref, 1, size, vf);
                printf("DCDISC VERIFY %s off=0x%X size=%u %s\n", seg->name, (unsigned)offset, (unsigned)size,
                       memcmp(ref, ram, size) == 0 ? "OK" : "MISMATCH");
                (void)got;
            }
            if (vf != NULL) {
                fclose(vf);
            }
            free(ref);
        }
#endif
        return 0;
    }

    snprintf(path, sizeof(path), "%s/assets_dc/%s.bin", gDcFsRoot, seg->name);


    int need_to_cache = 0;

#ifdef DC_PERF_HUD
    u64 sOpenT0 = timer_us_gettime64();
#endif
    FILE* f = fopen(path, "rb");
#ifdef DC_PERF_HUD
    gDcLastOpenUs = timer_us_gettime64() - sOpenT0;
#endif
    if (!f) {
        printf("DMA FAIL: Could not open %s\n", path);
        memset(ram, 0, size);
        return -1;
    }
    
    
    // Check if offset + size exceeds file size
    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    if (offset + size > (size_t)file_size) {
        printf("DMA WARN: %s offset 0x%X + size 0x%X > file size 0x%lX\n", 
               seg->name, (unsigned)offset, (unsigned)size, file_size);
        /* Past-the-.bin bytes: zero-fill (N64 reads ROM padding / next file). */
        memset(ram, 0, size);
        if (offset >= (size_t)file_size) {
            fclose(f);
            return 0;
        }
        size = (size_t)file_size - offset;
    }
    
    if ((file_size >= 2049) && (file_size <= (128 * 1024)) && (dmaFileBuf == NULL)) {
        dmaFileBuf = memalign(32, 128 * 1024);
    }
    if ((file_size < 2049) || (file_size > (128*1024)) || (strncmp(seg->name, "g_pn", 4) == 0) ||
        (dmaFileBuf == NULL)) {
        size_t read = dc_read_retry(&f, path, (long)offset, ram, size);
        if (read != size) {
            printf("DMA FAIL: %s read %zu bytes, wanted %zu\n", seg->name, read, size);
        }
        if (f != NULL) fclose(f);
        return 0;
    }
    
    if (strcmp(path, lastFn) != 0) {
        need_to_cache = 1;
    }

    if (need_to_cache) {
        if (dc_read_retry(&f, path, 0, dmaFileBuf, (size_t)file_size) == (size_t)file_size) {
            strncpy(lastFn, path, strlen(path)+1);
        } else {
            printf("DMA FAIL: could not cache %s\n", path);
            lastFn[0] = '\0'; /* don't serve later reads from a bad copy */
        }
    }
    if (f != NULL) fclose(f);
//    if (need_to_cache == 0)
  //      printf("DMAMGR !!! used cache for: %s\n", path);
    
    memcpy(ram, &dmaFileBuf[offset], size);
    if (!need_to_cache && size == 49152) {
        flush_texture_cache_external();
    }
    return 0;
}

static s32 DmaMgr_ReadFromDiscLocked(const VromEntry* seg, uintptr_t offset, void* ram, size_t size) {
    s32 ret;

#ifdef DC_PERF_HUD
    {
        u64 t0 = timer_us_gettime64();

        mutex_lock(&sDmaLock);
        t0 = timer_us_gettime64() - t0;
        if (t0 >= 5000) {
            printf("DMALOCK tid=%d waited %ums for %s\n", (int)thd_get_current()->tid, (unsigned)(t0 / 1000), seg->name);
        }
    }
#else
    mutex_lock(&sDmaLock);
#endif
    ret = DmaMgr_ReadFromDisc(seg, offset, ram, size);
    mutex_unlock(&sDmaLock);
    return ret;
}

/*
 * Audio ROM cache: all audio .bin data loaded into RAM at boot.
 * Eliminates per-DMA file I/O (fopen/fseek/fread/fclose) from the audio path.
 *
 * The three audio segments are contiguous in VROM space:
 *   Audiobank:  0x19020 - 0x44DE0  (~176 KB)
 *   Audioseq:   0x44DE0 - 0x94860  (~319 KB)
 *   Audiotable: 0x94860 - 0x4E5BF0 (~4.3 MB)
 * Total: ~4.67 MB (0x4CCBD0 bytes)
 */
extern u8 _AudiobankSegmentRomStart[];
extern u8 _AudiobankSegmentRomEnd[];
extern u8 _AudioseqSegmentRomStart[];
extern u8 _AudioseqSegmentRomEnd[];
extern u8 _AudiotableSegmentRomStart[];
extern u8 _AudiotableSegmentRomEnd[];

#define AUDIO_ROM_BASE  ((uintptr_t)_AudiobankSegmentRomStart)
#define AUDIO_ROM_END   ((uintptr_t)_AudiotableSegmentRomEnd)

/* Allocated at its loaded size: Audiobank + Audioseq + the AICA-ADPCM pool, which is
   ~140 KB smaller than the Audiotable span it replaces. Reads past the pool (inside the
   old span) still see zeros, as they did when this was a fixed-size zeroed array. */
static u8* sAudioRomData = NULL;
static uintptr_t sAudioRomLoadedEnd = 0; /* VROM address just past the resident data */
static int sAudioRomLoaded = 0;
static u8 __attribute__((aligned(32))) sAudioRomZeros[0x1000];

static void AudioRom_NotePastPool(u32 devAddr, u32 size) {
    static int sLogged = 0;

    if (!sLogged) {
        sLogged = 1;
        printf("AudioRom: read past the ADPCM pool at 0x%X (+0x%X), serving zeros\n", (unsigned)devAddr,
               (unsigned)size);
    }
}

static int AudioRom_LoadSegment(const char* name, uintptr_t vromStart, uintptr_t vromEnd) {
    uintptr_t offset = vromStart - AUDIO_ROM_BASE;
    size_t size = vromEnd - vromStart;
    char path[256];

    if (DcDisc_FileSize(name, ".bin") == (s32)size && DcDisc_Read(name, ".bin", 0, sAudioRomData + offset, size)) {
        printf("AudioRom: Loaded %s (%zu bytes) at cache offset 0x%X\n", name, size, (unsigned)offset);
        return 0;
    }

    snprintf(path, sizeof(path), "%s/assets_dc/%s.bin", gDcFsRoot, name);

    FILE* f = fopen(path, "rb");
    if (!f) {
        printf("AudioRom: Failed to open %s\n", path);
        return -1;
    }

    size_t nread = fread(sAudioRomData + offset, 1, size, f);
    fclose(f);

    if (nread != size) {
        printf("AudioRom: %s: read %zu bytes, expected %zu\n", name, nread, size);
        return -1;
    }

    printf("AudioRom: Loaded %s (%zu bytes) at cache offset 0x%X\n", name, size, (unsigned)offset);
    return 0;
}

/* AICA sample pool reader for aica_synth.c when the pool is not resident (audio thread). */
#ifdef DC_HITCH_LOG
volatile u32 gDcHitchAudioUs, gDcHitchAudioMaxUs, gDcHitchAudioDiscUs, gDcHitchAudioDiscN;
#endif

#ifdef DC_PERF
volatile u32 gDcAudReads, gDcAudBytes, gDcAudUs;
#endif
int DcAudio_ReadPool(u32 offset, void* dst, u32 len) {
    int ok;
#ifdef DC_PERF
    const u64 tPerf0 = timer_us_gettime64();
#endif
#ifdef DC_HITCH_LOG
    u64 t0 = timer_us_gettime64();
#endif

    mutex_lock(&sDmaLock); /* DcDisc shares one bounce buffer with the game's reads */
    ok = DcDisc_Read("adpcm_pool", ".bin", offset, dst, len);
    if (!ok) {
        char path[256];
        FILE* f;

        snprintf(path, sizeof(path), "%s/assets_dc/adpcm_pool.bin", gDcFsRoot);
        f = fopen(path, "rb");
        if (f != NULL) {
            fseek(f, offset, SEEK_SET);
            ok = (fread(dst, 1, len, f) == len);
            fclose(f);
        }
    }
    mutex_unlock(&sDmaLock);
#ifdef DC_HITCH_LOG
    gDcHitchAudioDiscUs += (u32)(timer_us_gettime64() - t0);
    gDcHitchAudioDiscN++;
#endif
#ifdef DC_PERF
    gDcAudReads++;
    gDcAudBytes += len;
    gDcAudUs += (u32)(timer_us_gettime64() - tPerf0);
#endif
    return ok;
}

void AudioRom_LoadAll(void) {
    uintptr_t poolOffset = (uintptr_t)_AudiotableSegmentRomStart - AUDIO_ROM_BASE;
    s32 poolSize = DcDisc_FileSize("adpcm_pool", ".bin");
    size_t needed;

    if (poolSize < 0) {
        /* no disc index (dcload): size it from the file */
        char path[256];
        FILE* f;

        snprintf(path, sizeof(path), "%s/assets_dc/adpcm_pool.bin", gDcFsRoot);
        f = fopen(path, "rb");
        if (f != NULL) {
            fseek(f, 0, SEEK_END);
            poolSize = ftell(f);
            fclose(f);
        }
    }
    if (poolSize <= 0) {
        printf("AudioRom: ERROR: adpcm_pool.bin missing\n");
        return;
    }
#ifndef DC_AICA_POOL_RESIDENT
    {
        /* MM: keep only Audiobank + Audioseq resident; the AICA sample pool (~5 MB) is
           streamed from disc into sound RAM per sample (aica_synth.c, DcAudio_ReadPool). */
        extern int gAicaPoolStreamed;

        needed = poolOffset;
        sAudioRomData = memalign(32, (needed + 31) & ~31);
        if (sAudioRomData == NULL) {
            printf("AudioRom: ERROR: cannot allocate %u bytes\n", (unsigned)needed);
            return;
        }
        if (AudioRom_LoadSegment("Audiobank", (uintptr_t)_AudiobankSegmentRomStart,
                                 (uintptr_t)_AudiobankSegmentRomEnd) != 0) {
            return;
        }
        if (AudioRom_LoadSegment("Audioseq", (uintptr_t)_AudioseqSegmentRomStart,
                                 (uintptr_t)_AudioseqSegmentRomEnd) != 0) {
            return;
        }
        gAicaPoolStreamed = 1;
        sAudioRomLoadedEnd = AUDIO_ROM_BASE + needed;
        sAudioRomLoaded = 1;
        printf("AudioRom: banks+sequences resident (%u bytes); adpcm_pool.bin (%ld bytes) streamed from disc\n",
               (unsigned)needed, (long)poolSize);
        return;
    }
#endif
    if ((uintptr_t)poolSize > AUDIO_ROM_END - (uintptr_t)_AudiotableSegmentRomStart) {
        /* resident mode reuses the Audiotable slot of the audio address space for the pool */
        printf("AudioRom: ERROR: adpcm_pool.bin too large to be resident (%ld)\n", (long)poolSize);
        return;
    }
    needed = poolOffset + poolSize;
    sAudioRomData = memalign(32, (needed + 31) & ~31);
    if (sAudioRomData == NULL) {
        printf("AudioRom: ERROR: cannot allocate %u bytes\n", (unsigned)needed);
        return;
    }

    if (AudioRom_LoadSegment("Audiobank",
            (uintptr_t)_AudiobankSegmentRomStart, (uintptr_t)_AudiobankSegmentRomEnd) != 0)
        return;
    if (AudioRom_LoadSegment("Audioseq",
            (uintptr_t)_AudioseqSegmentRomStart, (uintptr_t)_AudioseqSegmentRomEnd) != 0)
        return;
    /* The VADPCM Audiotable is no longer used at runtime (AICA hardware mixing).
       Reuse its cache region to hold the offline-transcoded AICA-ADPCM pool, and
       publish its base for the voice driver. */
    {
        extern const unsigned char* gAicaAdpcmPoolBase;
        uintptr_t offset = poolOffset;
        size_t cap = poolSize;
        char path[256];
        size_t nread;

        if (DcDisc_Read("adpcm_pool", ".bin", 0, sAudioRomData + offset, poolSize)) {
            nread = poolSize;
        } else {
            snprintf(path, sizeof(path), "%s/assets_dc/adpcm_pool.bin", gDcFsRoot);
            FILE* f = fopen(path, "rb");
            if (!f) {
                printf("AudioRom: Failed to open adpcm_pool.bin\n");
                return;
            }
            nread = fread(sAudioRomData + offset, 1, cap, f);
            fclose(f);
        }
        gAicaAdpcmPoolBase = sAudioRomData + offset;
        printf("AudioRom: Loaded adpcm_pool.bin (%zu bytes) at cache offset 0x%X\n",
               nread, (unsigned)offset);
    }

    sAudioRomLoadedEnd = AUDIO_ROM_BASE + needed;
    sAudioRomLoaded = 1;
    printf("AudioRom: All audio data resident in RAM (%u bytes)\n", (unsigned)needed);
}

/* Return a direct pointer into the audio ROM cache, or NULL if not resident.
   Avoids memcpy in the hot sample-data path. */
void* AudioRom_GetDirectPointer(u32 devAddr, u32 size) {
    if (sAudioRomLoaded && devAddr >= AUDIO_ROM_BASE && (devAddr + size) <= AUDIO_ROM_END) {
        if ((devAddr + size) <= sAudioRomLoadedEnd) {
            return sAudioRomData + (devAddr - AUDIO_ROM_BASE);
        }
        if ((devAddr >= sAudioRomLoadedEnd) && (size <= sizeof(sAudioRomZeros))) {
            AudioRom_NotePastPool(devAddr, size);
            return sAudioRomZeros;
        }
    }
    return NULL;
}

s32 DmaMgr_AudioDmaHandler(OSPiHandle* pihandle, OSIoMesg* mb, s32 direction) {
    u32 devAddr = mb->devAddr;
    void* ramAddr = mb->dramAddr;
    u32 size = mb->size;

    if (sAudioRomLoaded && devAddr >= AUDIO_ROM_BASE && (devAddr + size) <= AUDIO_ROM_END) {
        u32 have = (devAddr < sAudioRomLoadedEnd) ? sAudioRomLoadedEnd - devAddr : 0;

        if (have > size) {
            have = size;
        }
        memcpy(ramAddr, sAudioRomData + (devAddr - AUDIO_ROM_BASE), have);
        if (have < size) {
            AudioRom_NotePastPool(devAddr, size);
            memset((u8*)ramAddr + have, 0, size - have);
        }
    } else {
        DmaMgr_DmaRomToRam(devAddr, ramAddr, size);
    }

    if (mb->hdr.retQueue) {
        osSendMesg(mb->hdr.retQueue, NULL, OS_MESG_NOBLOCK);
    }

    return 0;
}



#ifdef DC_HITCH_LOG
/* Disc time spent on the game thread this frame (main.c prints it with long frames). */
u32 gDcHitchDmaUs, gDcHitchDmaCalls, gDcHitchDmaBytes, gDcHitchSlowUs;
const char* gDcHitchSlowName = "";
u32 gDcHitchDmaDst[4];
const char* gDcHitchSegName[24];
u32 gDcHitchSegUs[24], gDcHitchSegBytes[24];
int gDcHitchSegN;
kthread_t* gDcGameThread;
#endif

s32 DmaMgr_DmaRomToRam(uintptr_t rom, void* ram, size_t size) {
    extern void gfx_texture_cache_invalidate_range(void* addr, size_t size);
#ifdef DC_HITCH_LOG
    u64 t0 = timer_us_gettime64();
    s32 ret = DmaMgr_DmaRomToRamUnlocked(rom, ram, size);

    if (thd_get_current() == gDcGameThread) {
        u32 dt = (u32)(timer_us_gettime64() - t0);
        const VromEntry* seg = find_segment(rom);

        if (gDcHitchDmaCalls < 4) gDcHitchDmaDst[gDcHitchDmaCalls] = (u32)(uintptr_t)ram;
        {
            /* per-file totals for this frame (printed with long frames) */
            const char* nm = (seg != NULL) ? seg->name : "?";
            int k;
            for (k = 0; k < gDcHitchSegN; k++) {
                if (gDcHitchSegName[k] == nm) break;
            }
            if (k == gDcHitchSegN && k < 24) {
                gDcHitchSegName[k] = nm;
                gDcHitchSegUs[k] = 0;
                gDcHitchSegBytes[k] = 0;
                gDcHitchSegN++;
            }
            if (k < 24) {
                gDcHitchSegUs[k] += dt;
                gDcHitchSegBytes[k] += size;
            }
        }
        gDcHitchDmaUs += dt;
        gDcHitchDmaCalls++;
        gDcHitchDmaBytes += size;
        if (dt > gDcHitchSlowUs) {
            gDcHitchSlowUs = dt;
            gDcHitchSlowName = (seg != NULL) ? seg->name : "?";
        }
    }
#else
    s32 ret = DmaMgr_DmaRomToRamUnlocked(rom, ram, size);
#endif

    /* MM reuses RAM buffers for different textures (font glyphs, icons); the renderer's
       texture cache is keyed by address, so drop whatever it cached there. */
    gfx_texture_cache_invalidate_range(ram, size);
    return ret;
}

/*
 * Background loader (DMA_REQUEST_BACKGROUND): a FIFO of requests read by a worker
 * thread, so room, object and skybox loads no longer stop the game while the disc
 * seeks -- on N64 these DMAs ran alongside the game too. The worker only fills the
 * destination; the completion message is posted by the game thread
 * (DmaMgr_PumpBackground), since the port's message queues are not thread-safe.
 */
#define DC_BG_MAX 32

typedef struct {
    DmaRequest* req;
    void* ram;
    uintptr_t vrom;
    size_t size;
    OSMesgQueue* queue;
    OSMesg msg;
} DcBgLoad;

static DcBgLoad sBgLoads[DC_BG_MAX];
static volatile u32 sBgQueued = 0;    /* next free slot (game thread) */
static volatile u32 sBgDone = 0;      /* next slot the worker will read (worker) */
static volatile u32 sBgDelivered = 0; /* next completion to post (game thread) */
static semaphore_t sBgSem;
static int sBgStarted = 0;

static void* DmaMgr_BackgroundThread(void* arg) {
    (void)arg;
    for (;;) {
        DcBgLoad* load;

#ifndef DC_NO_ROOM_CACHE
        if (sem_trywait(&sBgSem) != 0) {
            if (DcRoomCache_PrefetchOne()) {
                continue;
            }
            sem_wait(&sBgSem);
        }
#else
        sem_wait(&sBgSem);
#endif
        load = &sBgLoads[sBgDone % DC_BG_MAX];
        DmaMgr_DmaRomToRamUnlocked(load->vrom, load->ram, load->size); /* cache invalidated in PumpBackground */
        sBgDone++;
    }
    return NULL;
}

s32 DmaMgr_RequestBackground(DmaRequest* req, void* ram, uintptr_t vrom, size_t size, OSMesgQueue* queue,
                             OSMesg msg) {
    DcBgLoad* load;

    if (!sBgStarted) {
        kthread_attr_t attr;

        sem_init(&sBgSem, 0);
        memset(&attr, 0, sizeof(attr));
        attr.stack_size = 16 * 1024;
        attr.prio = PRIO_DEFAULT + 1; /* below the game thread; it mostly waits on the disc */
        attr.label = "dma background";
        attr.disable_tls = true;
        sBgStarted = (thd_create_ex(&attr, DmaMgr_BackgroundThread, NULL) != NULL) ? 1 : -1;
#ifdef DC_PERF_HUD
        printf("DMA background loader %s (game thread tid=%d prio=%d)\n", (sBgStarted > 0) ? "started" : "FAILED",
               (int)thd_get_current()->tid, (int)thd_get_current()->prio);
#endif
    }
    if ((sBgStarted < 0) || (sBgQueued - sBgDelivered >= DC_BG_MAX)) {
        /* no worker, or the FIFO is full: load now, as before */
        return DmaMgr_RequestAsync(req, ram, vrom, size, 0, queue, msg);
    }

    if (req != NULL) {
        req->vromAddr = vrom; /* "started", so the caller doesn't issue it again */
    }
    load = &sBgLoads[sBgQueued % DC_BG_MAX];
    load->req = req;
    load->ram = ram;
    load->vrom = vrom;
    load->size = size;
    load->queue = queue;
    load->msg = msg;
    sBgQueued++;
    sem_signal(&sBgSem);
    return 0;
}

/* Game thread, once per frame: post the messages of finished background loads. */
void DmaMgr_PumpBackground(void) {
#ifdef DC_HITCH_LOG
    gDcGameThread = thd_get_current();
#endif
    while (sBgDelivered != sBgDone) {
        DcBgLoad* load = &sBgLoads[sBgDelivered % DC_BG_MAX];

        /* If the slot was handed a different file meanwhile (object exchange before the
           first load finished), this completion is stale: its queue now belongs to the
           newer request, which posts its own message when it lands. */
        {
            extern void gfx_texture_cache_invalidate_range(void* addr, size_t size);

            gfx_texture_cache_invalidate_range(load->ram, load->size); /* on the render thread */
        }
        if ((load->queue != NULL) && ((load->req == NULL) || (load->req->vromAddr == load->vrom))) {
            osSendMesg(load->queue, load->msg, OS_MESG_NOBLOCK);
        }
        sBgDelivered++;
    }
}

/* Before a game state is torn down: let in-flight loads land so nothing writes into
   freed memory, then post their messages. */
void DmaMgr_WaitBackgroundIdle(void) {
    while (sBgDone != sBgQueued) {
        thd_sleep(1);
    }
    DmaMgr_PumpBackground();
}

/* A synchronous load must not race a background load still in flight: the worker could
   land an older file on top of it (an object slot reused before its load finished). Every
   sync load waits for the whole queue. (Waiting only for overlapping loads was tried
   2026-12-16 to stop area-change freezes on a slow CD-R; on hardware it crashed scene setup
   right after Start, a scene file read while background loads were still landing. It is
   reverted until that is understood.) */
/* A game-thread read must not race a background load into the same memory (the background
   write would land after it). Only loads whose destination overlaps [ram, ram + size) are
   waited for: waiting for every pending load made each per-frame read (Link's animations,
   from RAM) stop the game until a mask or object finished loading -- ~0.25 s hitches on a
   slow drive. Slots from sBgDone to sBgQueued are pending; only this thread adds slots, and
   a slot is not reused before it is delivered. */
static int DmaMgr_BackgroundOverlaps(const void* ram, size_t size) {
    uintptr_t a = (uintptr_t)ram, b = a + size;
    u32 i;

    for (i = sBgDone; i != sBgQueued; i++) {
        const DcBgLoad* load = &sBgLoads[i % DC_BG_MAX];
        uintptr_t la = (uintptr_t)load->ram, lb = la + load->size;

        if (a < lb && la < b) {
            return 1;
        }
    }
    return 0;
}
static void DmaMgr_WaitBackgroundWrites(const void* ram, size_t size) {
/* Waiting only for overlapping loads (-DDC_BG_WAIT_OVERLAP) let loads stay in flight across
   frames, and the opening then rebooted the console silently just after Link falls down the
   hole (2026-12-20, bisected to ca3a475b9; cause not found yet). Every game-thread read waits
   for all pending loads again, as before ca3a475b9. */
#ifndef DC_BG_WAIT_OVERLAP
    (void)ram;
    (void)size;
    while (sBgStarted > 0 && sBgDone != sBgQueued && thd_get_current() != NULL) {
        thd_sleep(1);
    }
#else
    while (sBgStarted > 0 && sBgDone != sBgQueued && thd_get_current() != NULL && DmaMgr_BackgroundOverlaps(ram, size)) {
        thd_sleep(1);
    }
#endif
}

s32 DmaMgr_RequestSync(void* ram, uintptr_t vrom, size_t size) {
    DmaMgr_WaitBackgroundWrites(ram, size);
    return DmaMgr_DmaRomToRam(vrom, ram, size);
}


s32 DmaMgr_RequestAsync(DmaRequest* req, void* ram, uintptr_t vrom, size_t size, 
                        UNK_TYPE unk, OSMesgQueue* queue, void* msg) {
    s32 ret;

    DmaMgr_WaitBackgroundWrites(ram, size);
    ret = DmaMgr_DmaRomToRam(vrom, ram, size);
    
    // Mark that DMA was started (PC does it synchronously)
    if (req != NULL) {
        req->vromAddr = vrom;
    }
    
    if (queue) {
        osSendMesg(queue, msg, OS_MESG_NOBLOCK);
    }
    return ret;
}



s32 DmaMgr_RequestSyncDebug(void* ram, uintptr_t vrom, size_t size, const char* file, int line) {
    if (vrom > 0x4000000) {
        printf("DMA: BAD VROM 0x%08X from %s:%d\n", (unsigned int)vrom, file, line);
        memset(ram, 0, size);
        return -1;
    }
    return DmaMgr_RequestSync(ram, vrom, size);
}


s32 DmaMgr_RequestAsyncDebug(DmaRequest* req, void* ram, uintptr_t vrom, size_t size, 
                             u32 unk, OSMesgQueue* queue, OSMesg msg, const char* file, int line) {
    if (vrom > 0x4000000) {
        printf("DMA: BAD VROM 0x%08X from %s:%d\n", (unsigned int)vrom, file, line);
        memset(ram, 0, size);
        if (queue) {
            osSendMesg(queue, msg, OS_MESG_NOBLOCK);
        }
        return -1;
    }
    return DmaMgr_RequestAsync(req, ram, vrom, size, unk, queue, msg);
}



#ifdef DC_TEST_INPUT
static u32 sDcTestStick;
#endif
void PC_UpdateInput(void) {
    Input* input = &gPadMgr.inputs[0];
    // Store previous state
    input->prev = input->cur;

    maple_device_t *cont;
    cont_state_t *state;
    u16 buttons = 0;
    s8 stick_x = 0;
    s8 stick_y = 0;

    cont = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    if (cont) {
        state = (cont_state_t *)maple_dev_status(cont);
        if (state) {
            u32 btn = state->buttons;
#ifdef DC_TEST_FREEZE_AT
            btn = 0; /* comparison runs: the script only, as in the N64 build (no stray pad input) */
#endif
#ifdef DC_TEST_INPUT
            {
                /* test harness: press buttons on a schedule counted in input polls (one per game
                   frame), so Flycast runs can walk menus unattended. Script: src/dreamcast/test_input.h */
                typedef struct {
                    u32 poll;
                    u32 length;
                    u32 buttons;
                } DcTestPress;
                static const DcTestPress sScript[] = {
#include "dreamcast/test_input.h"
                };
                static u32 sPoll = 0;
                u32 k;
#ifdef DC_TEST_FREEZE_AT
                extern u32 gDcTestPlayFrames;

                sPoll = gDcTestPlayFrames; /* comparison runs: time from the start of play */
#endif

                sDcTestStick = 0;

                for (k = 0; k < sizeof(sScript) / sizeof(sScript[0]); k++) {
                    if (sPoll >= sScript[k].poll && sPoll < sScript[k].poll + sScript[k].length) {
                        /* bits 24-31 of `buttons`: analog stick, DC_TEST_STICK_* (forced below) */
                        sDcTestStick |= sScript[k].buttons & 0xFF000000u;
                        btn |= sScript[k].buttons & 0x00FFFFFFu;
                        if (sPoll == sScript[k].poll) /* once per press: serial lines cost frame time */
                            printf("TESTINPUT poll %u buttons 0x%X for %u\n", (unsigned)sPoll,
                                   (unsigned)sScript[k].buttons, (unsigned)sScript[k].length);
                    }
                }
#ifdef DC_TEST_STATESKIP
                {
                    extern u32 gDcTestPollNow;
                    gDcTestPollNow = sPoll;
                }
#endif
                sPoll++;
            }
#endif
#ifdef DC_TEST_HOLD_B
            {
                /* test harness: the Dreamcast B button held from gameplay frame 300 on */
                extern u8 gDcTestHoldB;

                if (gDcTestHoldB) {
                    btn |= CONT_B;
                }
            }
#endif
#if DEBUG_FEATURES
            int b_held = btn & CONT_B;
#endif
            // Face buttons
            if (btn & CONT_A)     buttons |= BTN_A;
            if (btn & CONT_X)     buttons |= BTN_B;
            if (btn & CONT_Y)     buttons |= BTN_L;
            if (btn & CONT_START) buttons |= BTN_START;
#if !DEBUG_FEATURES
            /* B is free outside debug builds (there it switches the D-pad between C and
               D buttons): give C-Left a face button too. D-pad left still works. */
            if (btn & CONT_B)     buttons |= BTN_CLEFT;
#endif

            // Triggers
#ifndef DC_TEST_FREEZE_AT
            if (state->ltrig > 0x7f) buttons |= BTN_Z;
            if (state->rtrig > 0x7f) buttons |= BTN_R;
#endif

            // D-Pad: B held = C-buttons, otherwise D-pad
#if DEBUG_FEATURES
            if (b_held) {
#endif
                if (btn & CONT_DPAD_UP)    buttons |= BTN_CUP;
                if (btn & CONT_DPAD_DOWN)  buttons |= BTN_CDOWN;
                if (btn & CONT_DPAD_LEFT)  buttons |= BTN_CLEFT;
                if (btn & CONT_DPAD_RIGHT) buttons |= BTN_CRIGHT;
#if DEBUG_FEATURES
            } else {
                if (btn & CONT_DPAD_UP)    buttons |= BTN_DUP;
                if (btn & CONT_DPAD_DOWN)  buttons |= BTN_DDOWN;
                if (btn & CONT_DPAD_LEFT)  buttons |= BTN_DLEFT;
                if (btn & CONT_DPAD_RIGHT) buttons |= BTN_DRIGHT;
            }
#endif
            // Analog Stick
            stick_x = state->joyx * 91 / 128;
            stick_y = -(state->joyy * 91 / 128);
#ifdef DC_TEST_FREEZE_AT
            stick_x = stick_y = 0;
#endif
#ifdef DC_TEST_INPUT
            if (sDcTestStick & 0x01000000u) stick_y = 80;  /* DC_TEST_STICK_UP */
            if (sDcTestStick & 0x02000000u) stick_y = -80; /* DC_TEST_STICK_DOWN */
            if (sDcTestStick & 0x04000000u) stick_x = -80; /* DC_TEST_STICK_LEFT */
            if (sDcTestStick & 0x08000000u) stick_x = 80;  /* DC_TEST_STICK_RIGHT */
            if (sDcTestStick & 0x10000000u) buttons |= BTN_R; /* R trigger */
            if (sDcTestStick & 0x20000000u) buttons |= BTN_Z; /* L trigger (Z target) */
#endif
        }
    }
    
    // Set current state
    input->cur.button = buttons;
    input->cur.stick_x = stick_x;
    input->cur.stick_y = stick_y;
    input->cur.errno = 0;


    // Calculate press/release 
    u16 buttonDiff = input->prev.button ^ input->cur.button;
    input->press.button |= (buttonDiff & input->cur.button);   // |= not =
    input->rel.button |= (buttonDiff & input->prev.button);    // |= not =
    input->press.stick_x += input->cur.stick_x - input->prev.stick_x;
    input->press.stick_y += input->cur.stick_y - input->prev.stick_y;
    PadUtils_UpdateRelXY(input);

}

