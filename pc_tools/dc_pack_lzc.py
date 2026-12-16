#!/usr/bin/env python3
"""Pack an assets_dc file as chunked LZ4 (<name>.lzc) to keep it resident in RAM.

Files the game re-reads on every scene change (gameplay_keep, Link's object, the HUD's
parameter_static) cost about half a second of disc time per load. Kept in RAM as LZ4
they take about 60% of their size and decode in a few tens of ms. Independent chunks
let partial reads decode only what they touch.

Layout (little-endian):
    "LZC1", u32 rawSize, u32 chunkSize, u32 numChunks,
    u32 offsets[numChunks + 1] (from the end of this table), LZ4 blocks.
The reader is DcLzc_Read in src/linux/reimpl.c (decoder: src/dreamcast/dc_lz4.c).
"""
import argparse
import importlib.util
import pathlib
import struct

ROOT = pathlib.Path(__file__).resolve().parent.parent
CHUNK = 16384

_spec = importlib.util.spec_from_file_location("mk_pausecache", ROOT / "tools" / "mk_pausecache.py")
_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_mod)
lz4_compress = _mod.lz4_block_compress
lz4_decompress = _mod.lz4_block_decompress


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("src", type=pathlib.Path)
    ap.add_argument("dst", type=pathlib.Path)
    args = ap.parse_args()

    raw = args.src.read_bytes()
    blocks = []
    for i in range(0, len(raw), CHUNK):
        piece = raw[i:i + CHUNK]
        comp = lz4_compress(piece)
        assert lz4_decompress(comp, len(piece)) == piece, i
        blocks.append(comp)
    offsets = [0]
    for b in blocks:
        offsets.append(offsets[-1] + len(b))
    out = b"LZC1" + struct.pack("<3I", len(raw), CHUNK, len(blocks))
    out += struct.pack(f"<{len(offsets)}I", *offsets) + b"".join(blocks)
    args.dst.write_bytes(out)
    print(f"{args.dst}: {len(raw)} -> {len(out)} bytes in {len(blocks)} chunks")


if __name__ == "__main__":
    main()
