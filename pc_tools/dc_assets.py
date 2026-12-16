#!/usr/bin/env python3
"""Build Majora's Mask's game data for the Dreamcast.

usage: pc_tools/dc_assets.py [-j N]       (KOS environment sourced; after `gmake -f Makefile.dc generated`)

Adapted from oot-dc's dc_assets.py + dc_meta.py. For every data
segment in the spec it writes:

    assets_dc/<segment>.bin          what the game DMAs at runtime (read from /cd or /pc)
    build_dc/assets/<segment>.elf    the same data linked at its segment address, used
                                     by the main link (--just-symbols) to resolve asset
                                     symbols such as gameplay_keep textures

plus build_dc/assets/segments.elf (every _<seg>SegmentRomStart/End, the D_XX000000 slot
constants and the audio Start/Size symbols) and src/dreamcast/vrom_table.h, which maps a
VROM address back to its .bin file.

Segment kinds:
  * C assets (objects, scenes, rooms, misc, interface, text): compiled for SH4, linked at
    the segment's base (0x02000000, 0x04000000, ... from mkldscript) and dumped.
  * yar archives (icon_item_static, item_name_static, map_*_static, schedule_dma_static):
    the N64 stores each member Yaz0-compressed behind a big-endian offset table. Here the
    members are stored uncompressed behind a native (little-endian) table, and
    src/code/sys_cmpdma.c copies instead of decompressing. A `*_syms` segment gets only
    the symbol ELF (it has no ROM data).
  * raw ROM files (Audiobank/Audioseq/Audiotable and the baserom/ includes): copied
    unchanged from extracted/n64-us/baserom.

VROM layout ("option A", as in oot-dc): recomputed from the Dreamcast sizes, in spec
order, so gDmaDataTable, the segment symbols and vrom_table.h all agree. Segments that
are not data (code, overlays) keep their ROM sizes so their slots stay realistic.
"""
import argparse
import concurrent.futures
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys

from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection

ROOT = pathlib.Path(__file__).resolve().parent.parent
os.chdir(ROOT)

VERSION = "n64-us"
EXT = pathlib.Path("extracted") / VERSION
BLD = pathlib.Path("build_dc")
OUT_ELF = BLD / "assets"
OUT_BIN = pathlib.Path("assets_dc")
META = BLD / "meta"
SPEC = BLD / "spec"

CC, LD, OBJCOPY, NM = "sh-elf-gcc", "sh-elf-ld", "sh-elf-objcopy", "sh-elf-nm"

CFLAGS = [
    "-c", "-O0", "-ml", "-m4-single", "-fdata-sections", "-fno-common", "-fno-toplevel-reorder", "-fno-zero-initialized-in-bss",
    "-D_LANGUAGE_C", "-DLINUX", "-D__DREAMCAST__", "-DASSET_BUILD",
    "-DF3DEX_GBI_2", "-DF3DEX_GBI_PL", "-DGBI_DOWHILE", "-DGBI_DEBUG",
    "-DMM_VERSION=N64_US", "-DNON_MATCHING", "-DAVOID_UB", "-DDEBUG_FEATURES=0", "-DNDEBUG",
    "-Wno-incompatible-pointer-types", "-Wno-int-conversion",
    "-Iinclude", "-Isrc", f"-I{EXT}", f"-I{BLD}", "-I.", "-include", "include/dc/libc_compat.h",
]

AUDIO_BLOBS = ("Audiobank", "Audioseq", "Audiotable")


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, **kw)


def check(cmd, what):
    r = run(cmd)
    if r.returncode != 0:
        raise RuntimeError(f"{what} failed:\n  {' '.join(map(str, cmd))}\n{r.stderr[-3000:]}")
    return r


# ---------------------------------------------------------------------------------------
# Spec metadata
# ---------------------------------------------------------------------------------------


def parse_spec():
    segs, order = {}, []
    for body in re.findall(r"beginseg(.*?)endseg", SPEC.read_text(), re.S):
        name = re.search(r'name\s+"([^"]+)"', body).group(1)
        ra = re.search(r"^\s*romalign\s+(\S+)", body, re.M)
        segs[name] = {
            "includes": re.findall(r'include\s+"([^"]+)"', body),
            "romalign": int(ra.group(1), 0) if ra else None,
            "syms": bool(re.search(r"^\s*flags\s+.*\bSYMS\b", body, re.M)),
        }
        order.append(name)
    return segs, order


def segment_bases():
    ld = META / "mm.ld"
    check(["tools/buildtools/mkldscript", SPEC, ld], "mkldscript")
    return {m.group(1): int(m.group(2), 16) for m in re.finditer(r"\.\.(\w+)\s+(0x[0-9A-Fa-f]+)\s*:", ld.read_text())}


def dma_order():
    hdr = BLD / "dmadata" / "dmadata_table_spec.h"
    return re.findall(r"DEFINE_DMA_ENTRY(?:_SYMS)?\((\w+),", hdr.read_text())


def baserom_sizes(order):
    d = (EXT / "baserom" / "dmadata").read_bytes()
    sizes = {}
    for i, name in enumerate(order):
        vs, ve = struct.unpack_from(">II", d, i * 16)
        sizes[name] = ve - vs
    return sizes


def compute_vrom_layout(order, sizes, romaligns):
    """mkldscript's _RomSize accumulation: align start and end by `romalign` where set."""
    layout, pos = {}, 0
    for name in order:
        ra = romaligns.get(name)
        if ra:
            pos = (pos + ra - 1) & ~(ra - 1)
        start = pos
        pos += sizes.get(name, 0)
        layout[name] = (start, pos)
        if ra:
            pos = (pos + ra - 1) & ~(ra - 1)
    return layout


def slot_constants():
    """D_XX000000 segment-slot constants referenced by the sources (value == name)."""
    r = run(["grep", "-rhoE", r"\bD_[0-9A-Fa-f]{2}000000\b", "src"])
    return {n: int(n[2:], 16) for n in set(r.stdout.split())}


def audio_symbols():
    """Sequence_N/Soundfont_N/SampleBank_N _Start/_Size from the ROM's own audio tables."""
    import yaml

    cfg = yaml.safe_load((pathlib.Path("baseroms") / VERSION / "config.yml").read_text())["variables"]
    code = (EXT / "baserom" / "code").read_bytes()
    code_vram = next(int(l.split(",")[1], 16) for l in (pathlib.Path("baseroms") / VERSION / "segments.csv").read_text().splitlines()
                     if l.startswith("code,"))
    syms = {}
    for prefix, var in (("Sequence", "gSequenceTable"), ("Soundfont", "gSoundFontTable"), ("SampleBank", "gSampleBankTable")):
        off = cfg[var] - code_vram
        (num,) = struct.unpack_from(">h", code, off)
        for i in range(num):
            rom, size = struct.unpack_from(">II", code, off + 16 + 16 * i)
            if size == 0:  # pointer entry (alias of another index)
                continue
            syms[f"{prefix}_{i}_Start"] = rom
            syms[f"{prefix}_{i}_Size"] = size
    return syms


# ---------------------------------------------------------------------------------------
# Sources
# ---------------------------------------------------------------------------------------


def source_for(include: str):
    """build_dc/assets/X.o (or X.yar.o / X.symbols.o) -> the C file it is built from."""
    rel = include[len("build_dc/"):]
    rel = re.sub(r"\.(yar|symbols)\.o$", ".o", rel)
    rel = rel[:-2] + ".c"
    for cand in (EXT / rel, pathlib.Path(rel)):
        if cand.is_file():
            return cand
    return None


def gen_text_headers():
    """assets/text/*.enc.h (the decomp's msgenc step)."""
    out_dir = BLD / "assets" / "text"
    out_dir.mkdir(parents=True, exist_ok=True)
    for src, enc, out in (("message_data.h", "nes", "message_data.enc.h"),
                          ("message_data_staff.h", "credits", "message_data_staff.enc.h")):
        pp = check(["gcc", "-E", "-P", "-xc", "-fno-dollars-in-identifiers", "-DMM_VERSION=N64_US", f"-I{EXT}", "-I.",
                    f"assets/text/{src}"], "text preprocess").stdout
        tmp = out_dir / (out + ".tmp")
        r = subprocess.run([".venv/bin/python3", "tools/text/msgenc.py", "--encoding", enc, "--charmap", "assets/text/charmap.txt",
                            "-", str(tmp)], input=pp, text=True, capture_output=True)
        if r.returncode != 0:
            raise RuntimeError("msgenc failed:\n" + r.stderr[-2000:])
        # unchanged text keeps its header time, so the message segments are not rebuilt every run
        write_if_changed(out_dir / out, tmp.read_bytes())
        tmp.unlink()


# ---------------------------------------------------------------------------------------
# Build steps
# ---------------------------------------------------------------------------------------


MTX_LITERAL = re.compile(r"(Mtx\s+\w+\s*=\s*)\{([-0-9,\s]+)\};")


def mtx_fixed_to_float(m):
    """ZAPD writes MM's matrices as the 16 raw s15.16 words of the N64 Mtx. On the
    Dreamcast Mtx is a float matrix (PR/gbi.h), so decode them: halfword k of words 0-7 is
    the integer part of element k and halfword k of words 8-15 its fraction, in
    gdSPDefMtx order (xx yx zx wx, xy yy zy wy, ...), which is also the float layout's."""
    words = [int(w) & 0xFFFFFFFF for w in m.group(2).replace(",", " ").split()]
    if len(words) != 16:
        return m.group(0)
    halves = []
    for w in words:
        halves += [w >> 16, w & 0xFFFF]
    vals = []
    for k in range(16):
        fixed = (halves[k] << 16) | halves[16 + k]
        if fixed & 0x80000000:
            fixed -= 1 << 32
        vals.append(fixed / 65536.0)
    rows = ", ".join("{ " + ", ".join(f"{v!r}f" for v in vals[r * 4:r * 4 + 4]) + " }" for r in range(4))
    return f"{m.group(1)}{{ {{ {rows} }} }}; /* dc_assets: decoded from N64 s15.16 */"


def dc_source(name, i, src):
    """The source to compile: src itself, or a copy with fixed-point Mtx literals decoded."""
    text = src.read_text()
    if not MTX_LITERAL.search(text):
        return src, []
    out = OUT_ELF / "src" / f"{name}_{i}.c"
    new = MTX_LITERAL.sub(mtx_fixed_to_float, text)
    if not out.exists() or out.read_text() != new:
        out.write_text(new)
    return out, [f"-I{src.parent}"]  # keep the original directory for its relative #includes


_mtimes = {}


def _mtime(path):
    """Modification time, cached (most segments include the same headers); None if missing."""
    t = _mtimes.get(path, False)
    if t is False:
        try:
            t = os.stat(path).st_mtime
        except OSError:
            t = None
        _mtimes[path] = t
    return t


def _deps_newer(dep, t_obj):
    """True if a gcc depfile is missing or lists a file newer than the object (or one that no
    longer exists). Header changes rebuild what includes them: before depfiles, only the
    source's own time counted, so a fixed CS_* macro left the old cutscene data in place."""
    try:
        text = dep.read_text()
    except OSError:
        return True
    text = text.replace("\\\n", " ")
    _, _, files = text.partition(":")
    for f in files.split():
        t = _mtime(f)
        if t is None or t > t_obj:
            return True
    return False


def compile_seg(name, srcs):
    objs = []
    for i, src in enumerate(srcs):
        o = OUT_ELF / "obj" / f"{name}_{i}.o"
        d = o.with_suffix(".d")
        csrc, extra = dc_source(name, i, src)
        t_obj = _mtime(str(o)) if o.exists() else None
        if t_obj is None or t_obj < csrc.stat().st_mtime or _deps_newer(d, t_obj):
            check([CC, *CFLAGS, *extra, "-MMD", "-MF", d, csrc, "-o", o], f"compile {name}")
            _mtimes.pop(str(o), None)
        objs.append(o)
    return objs


def write_if_changed(path, data):
    """Write `data` to `path` only if it differs, so unchanged outputs keep their times (the
    audio tables are rebuilt from Audiobank.bin / Audiotable.bin whenever those look newer)."""
    path = pathlib.Path(path)
    if path.exists() and path.stat().st_size == len(data) and path.read_bytes() == data:
        return
    path.write_bytes(data)


def defined_and_undefined(objs):
    defined, undefined = set(), set()
    for o in objs:
        for line in check([NM, o], "nm").stdout.splitlines():
            p = line.split()
            if len(p) >= 3 and p[1] in "TDRBCdtrb":
                defined.add(p[2])
            elif len(p) == 2 and p[0] == "U":
                undefined.add(p[1])
    return defined, undefined


def link_seg(name, objs, base, deps, elf, stubs):
    script = OUT_ELF / "ld" / f"{name}.ld"
    script.write_text(f"""SECTIONS {{
    . = 0x{base:08X};
    /* one input description, so writable and read-only data keep source order (as on the
       N64) instead of all .data before all .rodata; -fdata-sections gives each symbol its
       own section */
    .data : {{ *(.data .data.* .data.rel .data.rel.* .rodata .rodata.* .sdata .sdata.*) }}
    .bss : {{ *(.bss .bss.*) }}
    /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame) }}
}}
""")
    refs = ["-R", OUT_ELF / "segments.elf"]
    for d in sorted(deps):
        refs += ["-R", OUT_ELF / f"{d}.elf"]
    # Symbols this segment uses that no data segment defines (code symbols such as
    # gActorSetupOpaDL) resolve to 0 here and are stripped again afterwards: otherwise every
    # ELF would export them and the main link (--just-symbols) would see them defined twice.
    stub_ld = OUT_ELF / "ld" / f"{name}.stubs.ld"
    stub_ld.write_text("".join(f"{s} = 0;\n" for s in sorted(stubs)))
    check([LD, "-EL", "-e", "0", "-T", script, "-T", stub_ld, *refs, *objs, "-o", elf, "--no-check-sections"],
          f"link {name}")
    segsyms = [l.split()[-1] for l in run([NM, elf]).stdout.splitlines() if re.search(r"Segment(Rom)?(Start|End)$", l)]
    segsyms += sorted(stubs) + ["_gIdentityMtx", "_gIdentityMtxF"]
    if segsyms:
        strip = OUT_ELF / "ld" / f"{name}.strip"
        strip.write_text("\n".join(segsyms))
        run([OBJCOPY, f"--strip-symbols={strip}", elf])


def dump_bin(elf, out):
    tmp = out.with_name(out.name + ".tmp")
    check([OBJCOPY, "-O", "binary", "--only-section=.data", "--only-section=.rodata", "--only-section=.bss", elf, tmp], "objcopy")
    if not tmp.exists():
        return out.stat().st_size if out.exists() else 0
    write_if_changed(out, tmp.read_bytes())
    tmp.unlink()
    return out.stat().st_size


def make_archive(elf, out, strict):
    """DC yar: native u32 table [dataStart, end of member 1, ..., end of member n] then the
    members uncompressed, each padded to 16 bytes (Yaz0 members decompress to that
    padded size on the N64, and CmpDma_LoadAllFiles packs them back to back).

    strict: the archive has a *_syms segment, so code addresses members by symbol after
    CmpDma_LoadAllFiles; the packed layout must then equal the symbol layout. Archives
    without one are only loaded member by member (CmpDma_LoadFile by index)."""
    with open(elf, "rb") as f:
        e = ELFFile(f)
        data_sec = e.get_section_by_name(".data")
        data, base = data_sec.data(), data_sec["sh_addr"]
        syms = sorted(
            ((s["st_value"] - base, s["st_size"], s.name) for sec in e.iter_sections() if isinstance(sec, SymbolTableSection)
             for s in sec.iter_symbols() if s["st_info"]["type"] == "STT_OBJECT" and s["st_shndx"] != "SHN_UNDEF"),
        )
    members = bytearray()
    ends = []
    for off, size, sname in syms:
        if strict and off != len(members):
            raise RuntimeError(f"{elf}: member {sname} at +0x{off:X}, expected +0x{len(members):X} (layout would not match symbols)")
        chunk = bytes(data[off:off + size])
        chunk += bytes((-len(chunk)) % 16)
        members += chunk
        ends.append(len(members))
    table = struct.pack(f"<{len(ends) + 1}I", (len(ends) + 1) * 4, *ends)
    # entry 0 = dataStart; entry i (i >= 1) = end of member i-1 = start of member i (offsets from dataStart)
    blob = table + members
    blob += bytes((-len(blob)) % 16)
    write_if_changed(out, blob)
    return len(blob)


def write_segments_elf(order, layout, bases, sizes, extra):
    lines, seen = ["/* generated by pc_tools/dc_assets.py */"], set()

    def sym(n, v):
        if n not in seen:
            seen.add(n)
            lines.append(f".global {n}\n.set {n}, 0x{v & 0xFFFFFFFF:08X}")

    for name in order:
        s, e = layout[name]
        sym(f"__{name}SegmentRomStart", s)
        sym(f"__{name}SegmentRomEnd", e)
    for name, base in bases.items():
        if base < 0x80000000:  # data segments; the program defines its own code/overlay symbols
            sym(f"__{name}SegmentStart", base)
            sym(f"__{name}SegmentEnd", base + sizes.get(name, 0))
    for n, v in sorted(extra.items()):
        sym(f"_{n}", v)
    asm = OUT_ELF / "segments.S"
    asm.write_text("\n".join(lines) + "\n")
    check(["sh-elf-as", "-little", asm, "-o", OUT_ELF / "segments.o"], "as segments")
    check([LD, "-EL", "-e", "0", OUT_ELF / "segments.o", "-o", OUT_ELF / "segments.elf"], "ld segments")


def write_vrom_table(order, layout):
    p = pathlib.Path("src/dreamcast/vrom_table.h")
    out = ["// Generated by pc_tools/dc_assets.py: Dreamcast VROM layout (DC sizes for data segments).",
           "#ifndef VROM_TABLE_H", "#define VROM_TABLE_H", "",
           "typedef struct {", "    unsigned int vrom_start;", "    unsigned int vrom_end;", "    const char* name;", "} VromEntry;", "",
           "static VromEntry gVromTable[] = {"]
    for name in order:
        s, e = layout[name]
        out.append(f'    {{ 0x{s:08X}, 0x{e:08X}, "{name}" }},')
    out += ["    { 0, 0, NULL }", "};", "", "#endif", ""]
    text = "\n".join(out)
    if not p.exists() or p.read_text() != text:
        p.write_text(text)


# ---------------------------------------------------------------------------------------


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()
    if not shutil.which(CC):
        raise SystemExit(f"{CC} not on PATH: source the KallistiOS environ.sh first")
    for d in (OUT_ELF / "obj", OUT_ELF / "ld", OUT_ELF / "src", OUT_BIN, META):
        d.mkdir(parents=True, exist_ok=True)
    pool = concurrent.futures.ThreadPoolExecutor(args.j)

    segs, spec_order = parse_spec()
    bases = segment_bases()
    order = dma_order()
    romaligns = {n: segs.get(n, {}).get("romalign") for n in order}
    rom_sizes = baserom_sizes(order)
    extra = {**slot_constants(), **audio_symbols()}
    extra_asm = {f"_{k}" for k in extra}
    gen_text_headers()

    # Classify
    c_segs, archives, raws, skipped = {}, {}, [], []
    for name in order:
        incs = segs[name]["includes"]
        if name in AUDIO_BLOBS or (incs and all("/baserom/" in i for i in incs)):
            raws.append(name)
            continue
        asset_incs = [i for i in incs if i.startswith("build_dc/assets/")]
        if not asset_incs or len(asset_incs) != len(incs):
            continue  # code, overlays, buffers: not data
        srcs = [source_for(i) for i in asset_incs]
        if any(s is None for s in srcs):
            skipped.append((name, [i for i, s in zip(asset_incs, srcs) if s is None]))
            continue
        if any(i.endswith(".yar.o") for i in asset_incs):
            archives[name] = srcs
        c_segs[name] = srcs  # yar and syms segments compile too (the ELF gives the symbols)
    print(f"{len(c_segs)} C segments ({len(archives)} archives), {len(raws)} raw ROM files, {len(skipped)} without sources")
    for name, missing in skipped[:10]:
        print(f"  no source: {name}: {missing}")

    # 1. compile
    futs = {n: pool.submit(compile_seg, n, s) for n, s in c_segs.items()}
    objs, failed = {}, []
    for n, f in futs.items():
        try:
            objs[n] = f.result()
        except RuntimeError as e:
            failed.append((n, str(e)))
    if failed:
        print(f"\n{len(failed)} segment(s) failed to compile. First:\n{failed[0][1]}")
        raise SystemExit(1)
    print(f"compiled {len(objs)} segments")

    # 2. symbol dependencies between segments
    du = dict(zip(objs, pool.map(lambda n: defined_and_undefined(objs[n]), objs)))
    owner = {}
    for n, (d, _) in du.items():
        for s in d:
            owner.setdefault(s, n)
    deps = {n: {owner[s] for s in u if s in owner and owner[s] != n} for n, (_, u) in du.items()}
    segsym = re.compile(r"__?\w+Segment(Rom)?(Start|End)$")
    stubs = {n: {x for x in u if x not in owner and not segsym.match(x) and x not in extra_asm}
             for n, (_, u) in du.items()}
    with open(OUT_ELF / "code_refs.txt", "w") as f:
        f.write("# Asset data that points at program symbols. They are 0 in the .bin: the game must\n"
                "# patch them at load, or the data must not be used. segment: symbols\n")
        for n in sorted(stubs):
            if stubs[n]:
                f.write(f"{n}: {' '.join(sorted(stubs[n]))}\n")
    nrefs = sum(1 for v in stubs.values() if v)
    print(f"{nrefs} segment(s) point at program symbols (see {OUT_ELF}/code_refs.txt)")

    # 3. link twice: sizes first, then again with the final VROM layout (scenes refer to
    #    their rooms' ROM addresses, which depend on every earlier segment's DC size).
    def link_all(sizes):
        layout = compute_vrom_layout(order, sizes, romaligns)
        write_segments_elf(order, layout, bases, sizes, extra)
        new_sizes = dict(sizes)
        # dependencies first, so -R finds their ELFs
        done, pending = set(), set(objs)
        while pending:
            ready = [n for n in pending if deps[n] <= done | (deps[n] - pending)]
            if not ready:
                ready = list(pending)  # cycle: link anyway, symbols come from the previous pass
            results = {}
            for n in ready:
                elf = OUT_ELF / (f"{n}.elf" if (n not in archives or segs[n]["syms"]) else f"archive_{n}.elf")
                results[n] = pool.submit(link_seg, n, objs[n], bases.get(n, 0), deps[n] - {n}, elf, stubs[n])
            for n, f in results.items():
                f.result()
            done |= set(ready)
            pending -= set(ready)
        for n in objs:
            if segs[n]["syms"]:
                continue
            elf = OUT_ELF / (f"{n}.elf" if n not in archives else f"archive_{n}.elf")
            out = OUT_BIN / f"{n}.bin"
            new_sizes[n] = (make_archive(elf, out, n.replace('_yar', '_syms') in segs and n.endswith('_yar'))
                            if n in archives else dump_bin(elf, out))
        for n in objs:
            if segs[n]["syms"]:
                # Symbols only (no file on disc), but code uses SEGMENT_ROM_SIZE(x_syms) as the
                # unpacked size of the x_yar archive (the pause menu lays out its icon buffers
                # with it; 0 made the 24px and game-over icons load over the item icons).
                yar = OUT_BIN / f"{n[:-len('_syms')]}_yar.bin"
                if n.endswith("_syms") and yar.exists():
                    data = yar.read_bytes()
                    new_sizes[n] = len(data) - int.from_bytes(data[0:4], "little")
                else:
                    new_sizes[n] = 0
        return new_sizes, layout

    base_sizes = dict(rom_sizes)
    for n in raws:
        src = EXT / "baserom" / n
        write_if_changed(OUT_BIN / f"{n}.bin", src.read_bytes())
        base_sizes[n] = src.stat().st_size

    sizes, _ = link_all(base_sizes)
    sizes2, layout = link_all(sizes)
    changed = [n for n in objs if sizes2[n] != sizes[n]]
    if changed:
        raise SystemExit(f"segment sizes changed between passes: {changed[:5]}")
    write_segments_elf(order, layout, bases, sizes2, extra)
    write_vrom_table(order, layout)

    # 4. report
    with open(OUT_ELF / "size_map.txt", "w") as f:
        f.write(f"{'segment':<40} {'N64':>10} {'DC':>10}\n")
        for n in order:
            if n in objs or n in raws:
                f.write(f"{n:<40} {rom_sizes.get(n, 0):>10} {sizes2.get(n, 0):>10}\n")
    total = sum(sizes2[n] for n in list(objs) + raws)
    print(f"wrote {len(objs) + len(raws)} segments to {OUT_BIN}/ ({total / 1048576:.1f} MB), "
          f"segments.elf, src/dreamcast/vrom_table.h, {OUT_ELF}/size_map.txt")


if __name__ == "__main__":
    main()
