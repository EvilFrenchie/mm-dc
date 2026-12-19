#!/usr/bin/env python3
"""Pack the pause-menu asset files (and gameplay_keep) into assets_dc/pausecache.bin (LZ4).

The Dreamcast build keeps this blob resident in RAM and inflates the pause-menu
textures from it, instead of re-reading ~700 KB from the disc every time the pause
menu opens (see PauseCache_* in src/linux/reimpl.c).

Files read whole are one LZ4 block. Files the pause menu reads in small slices (the
floor maps and area names) are split into independently compressed CHUNK-byte blocks so
any slice can be inflated without the rest of the file.

An entry can cover just the start of a file (e.g. the English item names); reads past
the cached part go to the disc.

Layout (little endian):
    u32 magic 'PCH3'
    u32 count
    count * { char name[28]; u32 cached_size; u32 file_size; u32 chunk_size; u32 table_offset }
    per entry: (num_chunks + 1) u32 block offsets from file start (last = end)
    LZ4 block payloads
"""
import struct
import sys
from pathlib import Path

# (name, chunk size or None for a single block[, bytes to cache from the start])
CHUNK = 2048
FILES = [
    # MM: the item icon archive (all 32x32 RGBA32 icons, ~600 KB raw, ~295 KB packed). The
    # pause menu reads all of it every time it opens (about 0.2 s of disc in Flycast, more on
    # a real drive), and the HUD reads single icons from it on every area load and B/C button
    # change. 4 KB blocks, so a single icon inflates one or two blocks. Free RAM in the
    # heaviest areas was ~800 KB before this (DC_HEAP_LOW sweep, 2026-12-19). Link, gameplay_keep
    # and parameter_static are already resident as .lzc files; the other pause files are
    # small and use the packed disc copies.
    ("icon_item_static_yar", 4096),
    # Small files read on every area load (each a separate disc command: a seek on a real drive,
    # ~0.1 s each with a struggling CD-R): the sky textures and palette (also re-read on every
    # pause-menu close and sky change), the day text, the map (one ~2 KB piece per load) and the
    # outdoor gameplay_field_keep. ~125 KB packed together.
    ("d2_cloud_static", None),
    ("d2_fine_static", None),
    ("d2_fine_pal_static", None),
    ("week_static", None),
    ("map_grand_static", 2048),
    ("gameplay_field_keep", None),
]

MINMATCH = 4
MAX_OFFSET = 65535
CHAIN_DEPTH = 48


def lz4_block_compress(src: bytes) -> bytes:
    n = len(src)
    out = bytearray()
    # LZ4 end-of-block rules: last match must start >= 12 bytes before the end and the
    # last 5 bytes are always literals.
    match_limit = n - 12
    head = {}
    prev = [0] * n
    anchor = 0
    i = 0

    def emit(lit_start, lit_end, match_len, offset):
        lit_len = lit_end - lit_start
        token_lit = min(lit_len, 15)
        token_match = 0 if match_len == 0 else min(match_len - MINMATCH, 15)
        out.append((token_lit << 4) | token_match)
        if lit_len >= 15:
            rem = lit_len - 15
            while rem >= 255:
                out.append(255)
                rem -= 255
            out.append(rem)
        out.extend(src[lit_start:lit_end])
        if match_len:
            out.extend(struct.pack("<H", offset))
            if match_len - MINMATCH >= 15:
                rem = match_len - MINMATCH - 15
                while rem >= 255:
                    out.append(255)
                    rem -= 255
                out.append(rem)

    while i < match_limit:
        key = src[i:i + 4]
        best_len = 0
        best_off = 0
        cand = head.get(key, -1)
        depth = 0
        while cand >= 0 and i - cand <= MAX_OFFSET and depth < CHAIN_DEPTH:
            length = 4
            max_len = n - 5 - i
            while length < max_len and src[cand + length] == src[i + length]:
                length += 1
            if length > best_len:
                best_len = length
                best_off = i - cand
            nxt = prev[cand]
            if nxt >= cand:
                break
            cand = nxt
            depth += 1
        # insert current position
        prev[i] = head.get(key, -1)
        head[key] = i
        if best_len >= MINMATCH:
            emit(anchor, i, best_len, best_off)
            # index the skipped positions so later matches can find them
            end = i + best_len
            for j in range(i + 1, min(end, match_limit)):
                k = src[j:j + 4]
                prev[j] = head.get(k, -1)
                head[k] = j
            i = end
            anchor = i
        else:
            i += 1
    emit(anchor, n, 0, 0)
    return bytes(out)


def lz4_block_decompress(comp: bytes, raw_size: int) -> bytes:
    out = bytearray()
    p = 0
    while p < len(comp):
        token = comp[p]
        p += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = comp[p]
                p += 1
                lit += b
                if b != 255:
                    break
        out.extend(comp[p:p + lit])
        p += lit
        if p >= len(comp):
            break
        off = comp[p] | (comp[p + 1] << 8)
        p += 2
        mlen = token & 15
        if mlen == 15:
            while True:
                b = comp[p]
                p += 1
                mlen += b
                if b != 255:
                    break
        mlen += MINMATCH
        for _ in range(mlen):
            out.append(out[-off])
    assert len(out) == raw_size, (len(out), raw_size)
    return bytes(out)


def main():
    asset_dir = Path(sys.argv[1])
    dest = Path(sys.argv[2])
    entries = []
    for name, chunk, *limit in FILES:
        whole = (asset_dir / f"{name}.bin").read_bytes()
        raw = whole[:limit[0]] if limit else whole
        size = chunk or len(raw)
        blocks = []
        for i in range(0, len(raw), size):
            piece = raw[i:i + size]
            comp = lz4_block_compress(piece)
            assert lz4_block_decompress(comp, len(piece)) == piece, name
            blocks.append(comp)
        entries.append((name, len(raw), len(whole), size, blocks))
        print(f"  pausecache: {name:28} {len(raw):8} -> {sum(map(len, blocks)):8} ({len(blocks)} block(s))")

    header_size = 8 + len(entries) * 44
    tables_size = sum(4 * (len(e[4]) + 1) for e in entries)
    out = bytearray(struct.pack("<4sI", b"PCH3", len(entries)))
    table_off = header_size
    for (name, raw_size, file_size, size, blocks) in entries:
        out += struct.pack("<28sIIII", name.encode(), raw_size, file_size, size, table_off)
        table_off += 4 * (len(blocks) + 1)
    data_off = header_size + tables_size
    data = bytearray()
    for (_, _, _, _, blocks) in entries:
        for comp in blocks:
            out += struct.pack("<I", data_off + len(data))
            data += comp
        out += struct.pack("<I", data_off + len(data))
    out += data
    dest.write_bytes(out)
    print(f"  pausecache: wrote {dest} ({len(out)} bytes)")


if __name__ == "__main__":
    main()
