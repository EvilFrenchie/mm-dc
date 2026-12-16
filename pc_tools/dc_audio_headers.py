#!/usr/bin/env python3
"""Build the audio headers the game code includes, without the MIPS toolchain.

usage: pc_tools/dc_audio_headers.py [-j N]

Writes, under build_dc/assets/audio/:
    samplebank_table.h, soundfont_table.h        (tools/audio/atblgen, as the decomp does)
    soundfonts/*.h                               (tools/audio/sfc; soundfont_table.h includes them)
    sequence_sizes.h, soundfont_sizes.h          (read from the ROM's own audio tables)

The decomp gets the two size headers from MIPS objects (afile_sizes over assembled
sequences and soundfonts). The ROM already holds those sizes in gSequenceTable and
gSoundFontTable inside `code`, so they are read from there instead (as in oot-dc's
dc_extract.py). The Dreamcast build plays the ROM's own Audioseq/Audiobank/Audiotable
data, so it needs only these headers, not rebuilt audio.
"""
import argparse
import concurrent.futures
import os
import pathlib
import struct
import subprocess

import yaml

ROOT = pathlib.Path(__file__).resolve().parent.parent
VERSION = "n64-us"
EXT = ROOT / "extracted" / VERSION
BLD = ROOT / "build_dc"
OUT = BLD / "assets" / "audio"
TOOLS = ROOT / "tools" / "audio"
BUILD_DIR_TEXT = "build_dc"  # what $(BUILD_DIR) expands to inside the XMLs (repo-relative)


def run(cmd):
    subprocess.run([str(c) for c in cmd], cwd=ROOT, check=True)


def newer(out: pathlib.Path, src: pathlib.Path) -> bool:
    return out.exists() and out.stat().st_mtime >= src.stat().st_mtime


def code_vram_start() -> int:
    for line in (ROOT / "baseroms" / VERSION / "segments.csv").read_text().splitlines():
        name, _, vram = line.partition(",")
        if name == "code":
            return int(vram, 16)
    raise SystemExit("code segment not in segments.csv")


def read_table(code: bytes, code_vram: int, vram: int):
    """AudioTable: 16-byte header (s16 numEntries, ...) then 16-byte entries
    (u32 romAddr, u32 size, u8 medium, u8 cachePolicy, s16 shortData[3])."""
    off = vram - code_vram
    (num,) = struct.unpack_from(">h", code, off)
    return [struct.unpack_from(">II", code, off + 16 + 16 * i) for i in range(num)]


def write_sizes(path: pathlib.Path, prefix: str, guard: str, num_name: str, entries):
    lines = [f"#ifndef {guard}", f"#define {guard}", ""]
    count = 0
    for i, (_, size) in enumerate(entries):
        if size == 0:  # pointer entry (an alias of another sequence): no data of its own
            continue
        lines.append(f"#define {prefix}_{i}_SIZE 0x{size:X}")
        count += 1
    lines += ["", f"#define {num_name} {len(entries)}", "", "#endif", ""]
    path.write_text("\n".join(lines))
    print(f"{path.relative_to(ROOT)}: {count} sized of {len(entries)}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()
    pool = concurrent.futures.ThreadPoolExecutor(args.j)

    # 1. samples: wav -> aifc (sfc reads sample headers through the XML paths); copy blobs
    jobs = []
    for wav in (EXT / "assets" / "audio" / "samples").rglob("*.wav"):
        out = BLD / wav.relative_to(EXT).with_suffix(".aifc")
        if newer(out, wav):
            continue
        out.parent.mkdir(parents=True, exist_ok=True)
        mode = "vadpcm-half" if wav.name.endswith(".half.wav") else "vadpcm"
        jobs.append(pool.submit(run, [TOOLS / "sampleconv" / "sampleconv", mode, wav, out]))
    for blob in (EXT / "assets" / "audio" / "samples").rglob("*.bin"):
        out = BLD / blob.relative_to(EXT)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(blob.read_bytes())
    for j in jobs:
        j.result()
    print(f"samples: {len(jobs)} converted")

    # 2. XML copies with $(BUILD_DIR) substituted
    xmls = {"samplebanks": [], "soundfonts": []}
    for kind in xmls:
        for src in sorted((EXT / "assets" / "audio" / kind).glob("*.xml")):
            out = BLD / src.relative_to(EXT)
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_text(src.read_text().replace("$(BUILD_DIR)", BUILD_DIR_TEXT))
            xmls[kind].append(out.relative_to(ROOT))

    # 3. soundfont headers (sfc also writes .c/.name; only the .h is used)
    jobs = []
    for x in xmls["soundfonts"]:
        stem = x.with_suffix("")
        jobs.append(pool.submit(run, [TOOLS / "sfc", "--matching", x,
                                      stem.with_suffix(".c"), stem.with_suffix(".h"), stem.with_suffix(".name")]))
    for j in jobs:
        j.result()
    print(f"soundfonts: {len(jobs)} headers")

    # 4. tables
    OUT.mkdir(parents=True, exist_ok=True)
    run([TOOLS / "atblgen", "--banks", OUT / "samplebank_table.h", *xmls["samplebanks"]])
    run([TOOLS / "atblgen", "--fonts", OUT / "soundfont_table.h", *xmls["soundfonts"]])

    # 5. size headers from the ROM's tables
    cfg = yaml.safe_load((ROOT / "baseroms" / VERSION / "config.yml").read_text())["variables"]
    code = (EXT / "baserom" / "code").read_bytes()
    vram = code_vram_start()
    write_sizes(OUT / "sequence_sizes.h", "Sequence", "SEQUENCE_SIZES_H_", "NUM_SEQUENCES",
                read_table(code, vram, cfg["gSequenceTable"]))
    write_sizes(OUT / "soundfont_sizes.h", "Soundfont", "SOUNDFONT_SIZES_H_", "NUM_SOUNDFONTS",
                read_table(code, vram, cfg["gSoundFontTable"]))
    write_seq_font_table(OUT / "sequence_font_table.inc", code, vram, cfg["gSequenceFontTable"])


def write_seq_font_table(path: pathlib.Path, code: bytes, code_vram: int, vram: int) -> None:
    """gSequenceFontTable: u16 offsets (one per sequence), then per sequence a font count and
    font ids. The game reads the offsets as native u16, so they are stored little-endian here."""
    off = vram - code_vram
    (first,) = struct.unpack_from(">H", code, off)
    num = first // 2
    offsets = [struct.unpack_from(">H", code, off + 2 * i)[0] for i in range(num)]
    end = max(o + 1 + code[off + o] for o in offsets)
    data = bytearray(code[off:off + end])
    for i, o in enumerate(offsets):
        struct.pack_into("<H", data, 2 * i, o)
    lines = [f"/* generated by pc_tools/dc_audio_headers.py from the ROM: {num} sequences */"]
    for i in range(0, len(data), 16):
        lines.append(" ".join(f"0x{b:02X}," for b in data[i:i + 16]))
    path.write_text("\n".join(lines) + "\n")
    print(f"{path.relative_to(ROOT)}: {num} sequences, {len(data)} bytes")


if __name__ == "__main__":
    main()
