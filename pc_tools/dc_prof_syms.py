#!/usr/bin/env python3
"""Write the function table the on-console profiler (src/dreamcast/dc_prof.c) uses to name
and group its samples: assets_dc/prof_syms.bin, put on the disc next to the game data.

Layout (little-endian):
    "PSY2", u32 count, u32 addr[count] (sorted function starts),
    u8 category[count] (padded to 4 bytes), u32 nameOffset[count] (from the start of the
    names blob), names (NUL-terminated).
The console keeps addr[] and category[] in RAM (~80 KB for ~17k functions) and reads the
few names it shows from the disc. Categories must match DcProfCat in dc_prof.c.

    dc_prof_syms.py <elf> <out.bin> [nm]
"""
import re
import struct
import subprocess
import sys

# (category, regex on the function name); first match wins. Order matters.
CATEGORIES = [
    ("OS", r"^(genwait_|mutex_|thd_|sem_|cond_|irq_|spinlock|timer_|maple_|vmufb_|vmu_|vid_|dbgio|scif_|"
           r"malloc|free$|calloc|realloc|_malloc|_free|memalign|sbrk)"),
    ("LIB", r"^(mem(cpy|move|set|cmp)|str|sq_|__|L_|Longword|shz_|rintf|sqrtf|sinf|cosf|floorf|ceilf|"
            r"fabsf|atan2f|acosf|powf|bcopy|bzero)|\.lto_priv"),
    ("AUD", r"^(Audio|AicaSynth|aica|snd_|spu_|DcAudio|stream_|cache_insert|cache_acquire|cache_find|"
            r"cache_release|chan_|voice_|resolve$|calc_freq|calc_vol|calc_pan|sample_key|sample_lookup|Sfx)"),
    ("DISC", r"^(cdrom|fs_|iso_|iso9660|DmaMgr|DcDisc|DcLz4|DcLzc|DcInflate|inflate|DcAnim|gdc|CmpDma|"
             r"Yaz0|DcResident|DcFs|g1_)"),
    ("GPU", r"^(pvr_wait_ready|pvr_scene_finish|pvr_scene_begin)"),
    ("CMB", r"^(get_combiner_color|get_cc_|get_alpha_|parse_combiner|emit_cache_rebuild|pvr_ensure_header|"
            r"pvr_rebuild|pvr_poly_compile|pvr_poly_cxt|handle_setcombine|handle_othermode|"
            r"handle_setothermode|handle_rdpsetothermode|apply_|handle_geometrymode|"
            r"handle_set(prim|env|fog|blend|fill)color|combiner_)"),
    ("VTX", r"^(handle_vtx|build_light_matrices|recalc_MP|handle_mtx|handle_light|handle_movemem|"
            r"handle_moveword|mtx_ensure_batch|handle_popmtx)"),
    ("TRI", r"^(emit_|push_triangle|clip_polygon|flush_|handle_tri|handle_quad|pvr_submit|.*triangle)"),
    ("TEX", r"^(get_texture|handle_load|handle_settile|convert_|dc_txr_load16|swap_bytes_64|pad_texture|"
            r"glyph_|gfx_texture_cache|resolve_tile_texture|unswizzle|compute_tlut|vismono|pvr_txr|pvr_mem_)"),
    ("2D", r"^(draw_texrect|handle_texrect|handle_fillrect|handle_bg|draw_bg|handle_s2dex|handle_obj|"
           r"pause_backdrop)"),
    ("DL", r"^(walk_dl|pc_process_displaylist|pc_resolve_addr|handle_|pvr_list|pvr_dr|pvr_)"),
]
CATEGORY_IDS = {"GAME": 0, "OS": 1, "LIB": 2, "AUD": 3, "DISC": 4, "GPU": 5, "VTX": 6, "TRI": 7, "CMB": 8,
                "TEX": 9, "DL": 10, "2D": 11}


def category(name: str) -> int:
    for cat, pat in CATEGORIES:
        if re.search(pat, name):
            return CATEGORY_IDS[cat]
    return CATEGORY_IDS["GAME"]


def main() -> None:
    elf, out = sys.argv[1], sys.argv[2]
    nm = sys.argv[3] if len(sys.argv) > 3 else "sh-elf-nm"
    lines = subprocess.run([nm, "-n", elf], capture_output=True, text=True, check=True).stdout.splitlines()
    syms = {}
    for line in lines:
        parts = line.split()
        if len(parts) == 3 and parts[1] in "tTwW":
            addr = int(parts[0], 16)
            name = parts[2][1:] if parts[2].startswith("_") else parts[2]  # SH ELF prefixes C names with _
            syms.setdefault(addr, name)  # first name wins for aliases
    addrs = sorted(syms)
    names = b""
    offsets = []
    for a in addrs:
        offsets.append(len(names))
        names += syms[a].encode()[:63] + b"\0"
    cats = bytes(category(syms[a]) for a in addrs)
    cats += b"\0" * (-len(cats) % 4)
    data = b"PSY2" + struct.pack("<I", len(addrs)) + struct.pack(f"<{len(addrs)}I", *addrs) + cats
    data += struct.pack(f"<{len(addrs)}I", *offsets) + names
    open(out, "wb").write(data)
    counts = {}
    for a in addrs:
        counts[category(syms[a])] = counts.get(category(syms[a]), 0) + 1
    print(f"{out}: {len(addrs)} functions, {len(data) // 1024} KB; per category {sorted(counts.items())}")


if __name__ == "__main__":
    main()
