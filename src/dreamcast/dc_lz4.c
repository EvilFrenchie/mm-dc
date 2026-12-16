/*
 * Minimal LZ4 block format compressor/decompressor for the Dreamcast port (VMU saves).
 * Greedy single-probe hash matcher: not the fastest or tightest, but small, and save data
 * (mostly zeros, 0xFF erased flash and repeated backup copies) compresses to a few KB.
 * The output is a standard LZ4 block, so a stock decoder can read it.
 */
#include "dc_lz4.h"

#include <string.h>

#define MINMATCH 4
#define LASTLITERALS 5   /* the last 5 bytes are always literals */
#define MFLIMIT 12       /* a match may not start within the last 12 bytes */
#define HASH_LOG 12
#define MAX_DISTANCE 65535

static unsigned int read32(const unsigned char* p) {
    unsigned int v;
    memcpy(&v, p, 4);
    return v;
}

static unsigned int hash4(unsigned int v) {
    return (v * 2654435761u) >> (32 - HASH_LOG);
}

static unsigned char* put_len(unsigned char* op, size_t len) {
    while (len >= 255) {
        *op++ = 255;
        len -= 255;
    }
    *op++ = (unsigned char)len;
    return op;
}

size_t DcLz4_Bound(size_t srcLen) {
    return srcLen + srcLen / 255 + 16;
}

size_t DcLz4_Compress(const void* srcv, size_t srcLen, void* dstv, size_t dstCap) {
    static unsigned int table[1 << HASH_LOG];
    const unsigned char* src = srcv;
    unsigned char* op = dstv;
    const unsigned char* ip = src;
    const unsigned char* anchor = src;
    const unsigned char* const iend = src + srcLen;
    const unsigned char* const mflimit = (srcLen > MFLIMIT) ? iend - MFLIMIT : src;
    const unsigned char* const matchlimit = (srcLen > LASTLITERALS) ? iend - LASTLITERALS : src;

    if (dstCap < DcLz4_Bound(srcLen)) {
        return 0;
    }
    memset(table, 0xFF, sizeof(table));

    while (ip < mflimit) {
        unsigned int h = hash4(read32(ip));
        unsigned int cand = table[h];
        const unsigned char* ref = src + cand;

        table[h] = (unsigned int)(ip - src);
        if (cand == 0xFFFFFFFFu || (size_t)(ip - ref) > MAX_DISTANCE || read32(ref) != read32(ip)) {
            ip++;
            continue;
        }
        {
            const unsigned char* mp = ip + MINMATCH;
            const unsigned char* rp = ref + MINMATCH;
            size_t lit = (size_t)(ip - anchor);
            size_t mlen;
            unsigned char* token = op++;

            while (mp < matchlimit && *mp == *rp) {
                mp++;
                rp++;
            }
            mlen = (size_t)(mp - ip) - MINMATCH;

            *token = (unsigned char)(((lit >= 15) ? 15 : lit) << 4);
            if (lit >= 15) {
                op = put_len(op, lit - 15);
            }
            memcpy(op, anchor, lit);
            op += lit;
            *op++ = (unsigned char)(ip - ref);
            *op++ = (unsigned char)((ip - ref) >> 8);
            *token |= (unsigned char)((mlen >= 15) ? 15 : mlen);
            if (mlen >= 15) {
                op = put_len(op, mlen - 15);
            }
            ip = mp;
            anchor = ip;
        }
    }
    {
        size_t lit = (size_t)(iend - anchor);
        unsigned char* token = op++;

        *token = (unsigned char)(((lit >= 15) ? 15 : lit) << 4);
        if (lit >= 15) {
            op = put_len(op, lit - 15);
        }
        memcpy(op, anchor, lit);
        op += lit;
    }
    return (size_t)(op - (unsigned char*)dstv);
}

size_t DcLz4_Decompress(const void* srcv, size_t srcLen, void* dstv, size_t dstCap) {
    const unsigned char* ip = srcv;
    const unsigned char* const iend = ip + srcLen;
    unsigned char* op = dstv;
    unsigned char* const oend = op + dstCap;

    while (ip < iend) {
        unsigned int token = *ip++;
        size_t lit = token >> 4;
        size_t mlen;
        size_t off;

        if (lit == 15) {
            unsigned int b;
            do {
                if (ip >= iend) {
                    return (size_t)-1;
                }
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if ((size_t)(iend - ip) < lit || (size_t)(oend - op) < lit) {
            return (size_t)-1;
        }
        memcpy(op, ip, lit);
        op += lit;
        ip += lit;
        if (ip >= iend) {
            break; /* last sequence: literals only */
        }
        if (iend - ip < 2) {
            return (size_t)-1;
        }
        off = ip[0] | (ip[1] << 8);
        ip += 2;
        if (off == 0 || off > (size_t)(op - (unsigned char*)dstv)) {
            return (size_t)-1;
        }
        mlen = token & 15;
        if (mlen == 15) {
            unsigned int b;
            do {
                if (ip >= iend) {
                    return (size_t)-1;
                }
                b = *ip++;
                mlen += b;
            } while (b == 255);
        }
        mlen += MINMATCH;
        if ((size_t)(oend - op) < mlen) {
            return (size_t)-1;
        }
        while (mlen--) {
            *op = *(op - off);
            op++;
        }
    }
    return (size_t)(op - (unsigned char*)dstv);
}
