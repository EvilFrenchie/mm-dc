#!/usr/bin/env python3
"""Write LZ4-packed disc copies (<name>.lzd) of assets_dc/*.bin.

Scene, room and object files are read whole on every area change; packed they are about
55% of their size, so a load reads far less from the disc. The game reads a .lzd in one
disc command into the tail of the destination buffer and decodes it chunk by chunk toward
the front (DcDisc_ReadPacked in src/linux/reimpl.c). Before a chunk is decoded its input
is copied aside, so decoding chunk k must not reach the packed data of chunk k + 1; where
it would (near the end, when a well-packed chunk follows poorly packed ones), all of the
remaining packed data is copied aside first, which must fit the staging area. A file is
packed only when that works with the worst-case layout the game can use (sector padding
plus 31 bytes of DMA alignment) and it saves at least one sector.
Partial reads keep using the .bin.

Same layout as pc_tools/dc_pack_lzc.py ("LZC1", u32 rawSize, u32 chunkSize, u32 numChunks,
u32 offsets[numChunks + 1] from the end of the table, LZ4 blocks).

Usage: dc_pack_disc.py <assets_dc dir>  (only rewrites files whose .bin is newer)
"""
import importlib.util
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CHUNK = 16384
MAX_RAW = 1 << 20      # larger files are read in pieces (the ADPCM pool)
STAGE = 30 * 1024      # the game's staging area for packed data (DCDISC_STAGE)
MAX_CHUNKS = MAX_RAW // CHUNK
SKIP = {"prof_syms", "pausecache"}

_spec = importlib.util.spec_from_file_location("mk_pausecache", ROOT / "tools" / "mk_pausecache.py")
_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_mod)
lz4_compress = _mod.lz4_block_compress
lz4_decompress = _mod.lz4_block_decompress


def pack(raw: bytes):
    """The .lzd bytes, or None when packing would not help or is not safe in place."""
    if len(raw) == 0 or len(raw) > MAX_RAW:
        return None
    blocks = []
    for i in range(0, len(raw), CHUNK):
        piece = raw[i:i + CHUNK]
        comp = lz4_compress(piece)
        assert lz4_decompress(comp, len(piece)) == piece, i
        if len(comp) > STAGE:
            return None
        blocks.append(comp)
    if len(blocks) > MAX_CHUNKS:
        return None
    offsets = [0]
    for b in blocks:
        offsets.append(offsets[-1] + len(b))
    header = b"LZC1" + struct.pack("<3I", len(raw), CHUNK, len(blocks))
    header += struct.pack(f"<{len(offsets)}I", *offsets)
    out = header + b"".join(blocks)

    raw_sectors = (len(raw) + 2047) // 2048
    sectors = (len(out) + 2047) // 2048
    if sectors >= raw_sectors:
        return None
    start = len(raw) - sectors * 2048 - 31  # worst case: most padding, alignment rounds down
    if start < 0:
        return None
    for k in range(len(blocks) - 1):
        if (k + 1) * CHUNK > start + len(header) + offsets[k + 1]:
            # the game stages chunks k.. together from here on
            return out if offsets[-1] - offsets[k] <= STAGE else None
    return out


def main() -> None:
    d = pathlib.Path(sys.argv[1])
    made = kept = raw_total = packed_total = 0
    for src in sorted(d.glob("*.bin")):
        if src.stem in SKIP:
            continue
        dst = src.with_suffix(".lzd")
        if dst.exists() and dst.stat().st_mtime >= src.stat().st_mtime:
            kept += 1
            continue
        raw = src.read_bytes()
        out = pack(raw)
        if out is None:
            dst.unlink(missing_ok=True)
            continue
        dst.write_bytes(out)
        made += 1
        raw_total += len(raw)
        packed_total += len(out)
    print(f"dc_pack_disc: {made} packed ({raw_total} -> {packed_total} bytes), {kept} up to date")


if __name__ == "__main__":
    main()
