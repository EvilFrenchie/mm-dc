#!/usr/bin/env python3
"""Write the AICA transcoder's table JSON for MM from the ROM's own audio tables.

usage: pc_tools/dc_audio_tables.py OUT.json

tools/aica (from oot-dc) needs, per soundfont, its Audiobank offset/size, sample bank and
instrument/drum/sfx counts, and per sample bank its Audiotable offset. oot-dc shipped
that as a hand-made JSON for its OoT ROM; here it is read from gSoundFontTable and
gSampleBankTable in `code` (addresses from baseroms/n64-us/config.yml).

AudioTable entry: u32 romAddr, u32 size, u8 medium, u8 cachePolicy, s16 shortData1..3.
  soundfont:   shortData1 = sampleBank1 << 8 | sampleBank2, shortData2 = numInstruments << 8 |
               numDrums, shortData3 = numSfx
  sample bank: size 0 = pointer entry whose romAddr is the index of the bank it aliases
"""
import json
import pathlib
import struct
import sys

import yaml

ROOT = pathlib.Path(__file__).resolve().parent.parent
VERSION = "n64-us"


def table(code, code_vram, vram):
    off = vram - code_vram
    (num,) = struct.unpack_from(">h", code, off)
    return [struct.unpack_from(">IIBBhhh", code, off + 16 + 16 * i) for i in range(num)]


def main():
    out = pathlib.Path(sys.argv[1])
    cfg = yaml.safe_load((ROOT / "baseroms" / VERSION / "config.yml").read_text())["variables"]
    code = (ROOT / "extracted" / VERSION / "baserom" / "code").read_bytes()
    code_vram = next(int(l.split(",")[1], 16) for l in (ROOT / "baseroms" / VERSION / "segments.csv").read_text().splitlines()
                     if l.startswith("code,"))

    banks = []
    for i, (rom, size, *_rest) in enumerate(table(code, code_vram, cfg["gSampleBankTable"])):
        if size == 0:
            banks.append({"index": i, "is_ptr": True, "alias_of": rom, "rom_addr": None, "size": None})
        else:
            banks.append({"index": i, "is_ptr": False, "alias_of": None, "rom_addr": rom, "size": size})

    def resolve(b):
        seen = set()
        while b is not None and b < len(banks) and banks[b]["is_ptr"] and b not in seen:
            seen.add(b)
            b = banks[b]["alias_of"]
        return b

    fonts = []
    for i, (rom, size, _medium, _cache, sd1, sd2, sd3) in enumerate(table(code, code_vram, cfg["gSoundFontTable"])):
        bank1, bank2 = (sd1 >> 8) & 0xFF, sd1 & 0xFF
        fonts.append({
            "index": i, "rom_addr": rom, "size": size,
            "bank_normal_reported": bank1, "bank_normal": resolve(bank1),
            "bank_dd": None if bank2 == 0xFF else bank2,
            "num_instruments": (sd2 >> 8) & 0xFF, "num_drums": sd2 & 0xFF, "num_sfx": sd3 & 0xFFFF,
        })

    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps({"version": VERSION, "fake_banks": {}, "sample_banks": banks, "soundfonts": fonts}, indent=2))
    print(f"{out}: {len(banks)} sample banks, {len(fonts)} soundfonts")


if __name__ == "__main__":
    main()
