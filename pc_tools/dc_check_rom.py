#!/usr/bin/env python3
"""Check a Majora's Mask cartridge dump and install it as baseroms/n64-us/baserom.z64.

usage: python3 pc_tools/dc_check_rom.py /path/to/dump.(z64|n64|v64)

Accepts any of the three N64 byte orders and converts to big-endian (.z64). Only the
US retail ROM (NZSE) is supported by the decomp, so anything else is reported and not
installed.
"""
import hashlib
import pathlib
import sys

US_MD5 = "2a0a8acb61538235bc1094d297fb6556"  # retail cartridge (compressed)
US_DECOMPRESSED_MD5 = "f46493eaa0628827dbd6ad3ecd8d65d6"  # already decompressed ROM

KNOWN = {
    US_MD5: "US (NZSE)",
    US_DECOMPRESSED_MD5: "US (NZSE), decompressed",
}


def to_z64(data: bytes) -> tuple[bytes, str]:
    head = data[:4]
    if head == b"\x80\x37\x12\x40":
        return data, "z64 (big-endian)"
    if head == b"\x37\x80\x40\x12":  # 16-bit byte-swapped
        out = bytearray(data)
        out[0::2], out[1::2] = data[1::2], data[0::2]
        return bytes(out), "v64 (byte-swapped)"
    if head == b"\x40\x12\x37\x80":  # 32-bit little-endian
        out = bytearray(len(data))
        out[0::4], out[1::4], out[2::4], out[3::4] = data[3::4], data[2::4], data[1::4], data[0::4]
        return bytes(out), "n64 (little-endian)"
    raise SystemExit("Not an N64 ROM (unknown header %s)" % head.hex())


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    src = pathlib.Path(sys.argv[1]).expanduser()
    data, order = to_z64(src.read_bytes())
    md5 = hashlib.md5(data).hexdigest()
    title = data[0x20:0x34].decode("ascii", "replace").strip()
    code = data[0x3B:0x3F].decode("ascii", "replace")

    print(f"file:   {src} ({len(data) / 1048576:.0f} MB, {order})")
    print(f"header: '{title}' game code {code}")
    print(f"md5:    {md5}")

    if md5 not in KNOWN:
        hint = ""
        if code.startswith("NZS") and code != "NZSE":
            hint = " This looks like a non-US Majora's Mask; the decomp builds only from the US ROM."
        elif code == "NZSE":
            hint = " It is a US cart but the checksum differs: redump it (bad read, or a modified ROM)."
        raise SystemExit("Not a supported ROM." + hint)

    dst = pathlib.Path(__file__).resolve().parent.parent / "baseroms" / "n64-us" / "baserom.z64"
    dst.write_bytes(data)
    print(f"OK: {KNOWN[md5]}. Installed as {dst}")


if __name__ == "__main__":
    main()
