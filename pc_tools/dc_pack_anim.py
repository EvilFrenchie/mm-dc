#!/usr/bin/env python3
"""Pack assets_dc/link_animetion.bin into assets_dc/link_animetion.daz.

Link's animation file (3 MB) is read a frame at a time, every frame, so it has to stay in
RAM. Packed, it takes about half that. The file is a run of s16 animation frames, each
PLAYER frame being FRAME_HALVES values, so each value is stored as the difference from the
same value one frame earlier, low bytes then high bytes, then raw deflate. Blocks are
independent (the delta restarts in each), so the game inflates only the block it needs.

Layout (little-endian):
    "LAZ1", u32 rawSize, u32 blockSize, u32 numBlocks, u32 frameHalves,
    u32 offsets[numBlocks + 1] (from the end of this table), block streams.
The decoder is DcAnim_* in src/linux/reimpl.c.
"""
import argparse
import pathlib
import struct
import zlib

BLOCK_SIZE = 8192
FRAME_HALVES = 67  # (PLAYER_LIMB_MAX limbs + root translation) * 3 + 1 face value


def encode_block(raw: bytes) -> bytes:
    n = len(raw) // 2
    h = struct.unpack(f"<{n}H", raw)
    d = [h[i] if i < FRAME_HALVES else (h[i] - h[i - FRAME_HALVES]) & 0xFFFF for i in range(n)]
    planes = bytes(x & 0xFF for x in d) + bytes(x >> 8 for x in d)
    c = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
    return c.compress(planes) + c.flush()


def decode_block(comp: bytes, size: int) -> bytes:
    planes = zlib.decompress(comp, -15)
    n = size // 2
    d = [planes[i] | (planes[n + i] << 8) for i in range(n)]
    for i in range(FRAME_HALVES, n):
        d[i] = (d[i] + d[i - FRAME_HALVES]) & 0xFFFF
    return struct.pack(f"<{n}H", *d)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("src", type=pathlib.Path)
    ap.add_argument("dst", type=pathlib.Path)
    args = ap.parse_args()

    raw = args.src.read_bytes()
    if len(raw) % 2:
        raise SystemExit(f"{args.src}: odd size")
    blocks = []
    for i in range(0, len(raw), BLOCK_SIZE):
        piece = raw[i:i + BLOCK_SIZE]
        comp = encode_block(piece)
        assert decode_block(comp, len(piece)) == piece
        blocks.append(comp)
    offsets = [0]
    for b in blocks:
        offsets.append(offsets[-1] + len(b))
    out = b"LAZ1" + struct.pack("<4I", len(raw), BLOCK_SIZE, len(blocks), FRAME_HALVES)
    out += struct.pack(f"<{len(offsets)}I", *offsets) + b"".join(blocks)
    args.dst.write_bytes(out)
    print(f"{args.dst}: {len(raw)} -> {len(out)} bytes in {len(blocks)} blocks")


if __name__ == "__main__":
    main()
