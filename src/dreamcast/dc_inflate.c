/*
 * Small raw-deflate (RFC 1951) decoder for data packed offline by pc_tools (Python zlib,
 * wbits=-15). Written for the Dreamcast port in the style of zlib's contrib/puff: canonical
 * Huffman tables. Codes of up to FASTBITS bits (nearly all of them) are resolved with one
 * table lookup on the bit buffer; longer codes and the end of the input fall back to the
 * bit-at-a-time decode. (Bit-at-a-time only took 7-10 ms per 8 KB block of Link's
 * animations, a visible hitch whenever a new animation started.) Inputs are trusted build
 * outputs, but every read is still bounds-checked so a bad file fails instead of
 * scribbling memory.
 */
#include "dc_inflate.h"

#include <setjmp.h>

#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30
#define FIXLCODES 288

typedef struct {
    unsigned char* out;
    size_t outlen;
    size_t outcnt;
    const unsigned char* in;
    size_t inlen;
    size_t incnt;
    unsigned int bitbuf;
    unsigned int bitcnt;
    jmp_buf env;
} State;

#define FASTBITS 9

typedef struct {
    short* count;
    short* symbol;
    unsigned short* fast; /* [1 << FASTBITS]: (symbol << 4) | length, 0 = code longer than FASTBITS */
} Huffman;

static int bits(State* s, int need) {
    /* unsigned and 64-bit: decode_fast keeps up to 32 bits buffered, so a signed shift would
       smear the top bit and a 32-bit value could overflow while topping up */
    unsigned long long val = s->bitbuf;

    while (s->bitcnt < (unsigned)need) {
        if (s->incnt == s->inlen) {
            longjmp(s->env, 1);
        }
        val |= (unsigned long long)s->in[s->incnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = (unsigned int)(val >> need);
    s->bitcnt -= need;
    return (int)(val & ((1ull << need) - 1));
}

static int stored(State* s) {
    unsigned len;

    s->incnt -= s->bitcnt >> 3; /* decode_fast may have buffered whole bytes past the header */
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->incnt + 4 > s->inlen) {
        return 2;
    }
    len = s->in[s->incnt++];
    len |= s->in[s->incnt++] << 8;
    if (s->in[s->incnt++] != (~len & 0xff) || s->in[s->incnt++] != ((~len >> 8) & 0xff)) {
        return -2;
    }
    if (s->incnt + len > s->inlen) {
        return 2;
    }
    if (s->outcnt + len > s->outlen) {
        return 1;
    }
    while (len--) {
        s->out[s->outcnt++] = s->in[s->incnt++];
    }
    return 0;
}

static int decode(State* s, const Huffman* h) {
    int code = 0, first = 0, index = 0, len, count;

    for (len = 1; len <= MAXBITS; len++) {
        code |= bits(s, 1);
        count = h->count[len];
        if (code - count < first) {
            return h->symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -10;
}

static int construct(Huffman* h, const short* length, int n) {
    int symbol, len, left;
    short offs[MAXBITS + 1];

    for (len = 0; len <= MAXBITS; len++) {
        h->count[len] = 0;
    }
    for (symbol = 0; symbol < n; symbol++) {
        h->count[length[symbol]]++;
    }
    if (h->count[0] == n) {
        return 0;
    }
    left = 1;
    for (len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) {
            return left;
        }
    }
    offs[1] = 0;
    for (len = 1; len < MAXBITS; len++) {
        offs[len + 1] = offs[len] + h->count[len];
    }
    for (symbol = 0; symbol < n; symbol++) {
        if (length[symbol] != 0) {
            h->symbol[offs[length[symbol]]++] = symbol;
        }
    }
    return left;
}

/* Fill h->fast from the code lengths (canonical codes, stored bit-reversed in the stream). */
static void build_fast(Huffman* h, const short* length, int n) {
    unsigned short next[MAXBITS + 1];
    unsigned code = 0;
    int len, symbol;

    for (len = 1; len <= MAXBITS; len++) {
        code = (code + (len > 1 ? h->count[len - 1] : 0)) << 1;
        next[len] = (unsigned short)code;
    }
    for (code = 0; code < (1u << FASTBITS); code++) {
        h->fast[code] = 0;
    }
    for (symbol = 0; symbol < n; symbol++) {
        unsigned c, rev = 0, i;

        len = length[symbol];
        if (len == 0) {
            continue;
        }
        c = next[len]++;
        if (len > FASTBITS) {
            continue;
        }
        for (i = 0; i < (unsigned)len; i++) {
            rev = (rev << 1) | ((c >> i) & 1);
        }
        for (i = rev; i < (1u << FASTBITS); i += 1u << len) {
            h->fast[i] = (unsigned short)((symbol << 4) | len);
        }
    }
}

static int decode_fast(State* s, const Huffman* h) {
    unsigned e, len;

    while (s->bitcnt <= 24 && s->incnt < s->inlen) {
        s->bitbuf |= (unsigned)s->in[s->incnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    e = h->fast[s->bitbuf & ((1u << FASTBITS) - 1)];
    len = e & 15;
    if (len != 0 && len <= s->bitcnt) {
        s->bitbuf >>= len;
        s->bitcnt -= len;
        return (int)(e >> 4);
    }
    return decode(s, h); /* long code, or the end of the input */
}

static int codes(State* s, const Huffman* lencode, const Huffman* distcode) {
    static const short lens[29] = { 3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static const short lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const short dists[30] = { 1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                     193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const short dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    int symbol, len;
    unsigned dist;

    do {
        symbol = decode_fast(s, lencode);
        if (symbol < 0) {
            return symbol;
        }
        if (symbol < 256) {
            if (s->outcnt == s->outlen) {
                return 1;
            }
            s->out[s->outcnt++] = (unsigned char)symbol;
        } else if (symbol > 256) {
            symbol -= 257;
            if (symbol >= 29) {
                return -10;
            }
            len = lens[symbol] + bits(s, lext[symbol]);
            symbol = decode_fast(s, distcode);
            if (symbol < 0) {
                return symbol;
            }
            if (symbol >= 30) {
                return -11;
            }
            dist = dists[symbol] + bits(s, dext[symbol]);
            if (dist > s->outcnt) {
                return -11;
            }
            if (s->outcnt + len > s->outlen) {
                return 1;
            }
            while (len--) {
                s->out[s->outcnt] = s->out[s->outcnt - dist];
                s->outcnt++;
            }
        }
    } while (symbol != 256);
    return 0;
}

static int fixed(State* s) {
    static int virgin = 1;
    static short lencnt[MAXBITS + 1], lensym[FIXLCODES];
    static short distcnt[MAXBITS + 1], distsym[MAXDCODES];
    static unsigned short lenfast[1 << FASTBITS], distfast[1 << FASTBITS];
    static Huffman lencode, distcode;

    if (virgin) {
        int symbol;
        short lengths[FIXLCODES];

        lencode.count = lencnt;
        lencode.symbol = lensym;
        lencode.fast = lenfast;
        distcode.count = distcnt;
        distcode.symbol = distsym;
        distcode.fast = distfast;
        for (symbol = 0; symbol < 144; symbol++) {
            lengths[symbol] = 8;
        }
        for (; symbol < 256; symbol++) {
            lengths[symbol] = 9;
        }
        for (; symbol < 280; symbol++) {
            lengths[symbol] = 7;
        }
        for (; symbol < FIXLCODES; symbol++) {
            lengths[symbol] = 8;
        }
        construct(&lencode, lengths, FIXLCODES);
        build_fast(&lencode, lengths, FIXLCODES);
        for (symbol = 0; symbol < MAXDCODES; symbol++) {
            lengths[symbol] = 5;
        }
        construct(&distcode, lengths, MAXDCODES);
        build_fast(&distcode, lengths, MAXDCODES);
        virgin = 0;
    }
    return codes(s, &lencode, &distcode);
}

static int dynamic(State* s) {
    static const short order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    int nlen, ndist, ncode, index, err;
    short lengths[MAXLCODES + MAXDCODES];
    short lencnt[MAXBITS + 1], lensym[MAXLCODES];
    short distcnt[MAXBITS + 1], distsym[MAXDCODES];
    unsigned short lenfast[1 << FASTBITS], distfast[1 << FASTBITS];
    Huffman lencode = { lencnt, lensym, lenfast };
    Huffman distcode = { distcnt, distsym, distfast };

    nlen = bits(s, 5) + 257;
    ndist = bits(s, 5) + 1;
    ncode = bits(s, 4) + 4;
    if (nlen > MAXLCODES || ndist > MAXDCODES) {
        return -3;
    }
    for (index = 0; index < ncode; index++) {
        lengths[order[index]] = bits(s, 3);
    }
    for (; index < 19; index++) {
        lengths[order[index]] = 0;
    }
    if (construct(&lencode, lengths, 19) != 0) {
        return -4;
    }
    index = 0;
    while (index < nlen + ndist) {
        int symbol = decode(s, &lencode);
        int len;

        if (symbol < 0) {
            return symbol;
        }
        if (symbol < 16) {
            lengths[index++] = symbol;
        } else {
            len = 0;
            if (symbol == 16) {
                if (index == 0) {
                    return -5;
                }
                len = lengths[index - 1];
                symbol = 3 + bits(s, 2);
            } else if (symbol == 17) {
                symbol = 3 + bits(s, 3);
            } else {
                symbol = 11 + bits(s, 7);
            }
            if (index + symbol > nlen + ndist) {
                return -6;
            }
            while (symbol--) {
                lengths[index++] = len;
            }
        }
    }
    if (lengths[256] == 0) {
        return -9;
    }
    err = construct(&lencode, lengths, nlen);
    if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1])) {
        return -7;
    }
    err = construct(&distcode, lengths + nlen, ndist);
    if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1])) {
        return -8;
    }
    build_fast(&lencode, lengths, nlen);
    build_fast(&distcode, lengths + nlen, ndist);
    return codes(s, &lencode, &distcode);
}

size_t DcInflate(const void* src, size_t srcLen, void* dst, size_t dstLen) {
    State s;
    int last, type, err;

    s.out = dst;
    s.outlen = dstLen;
    s.outcnt = 0;
    s.in = src;
    s.inlen = srcLen;
    s.incnt = 0;
    s.bitbuf = 0;
    s.bitcnt = 0;

    if (setjmp(s.env) != 0) {
        return (size_t)-1; /* ran out of input */
    }
    do {
        last = bits(&s, 1);
        type = bits(&s, 2);
        err = (type == 0) ? stored(&s) : (type == 1) ? fixed(&s) : (type == 2) ? dynamic(&s) : -1;
        if (err != 0) {
            return (size_t)-1;
        }
    } while (!last);
    return s.outcnt;
}
