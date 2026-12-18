# Majora's Mask for Dreamcast

A native Sega Dreamcast port of *The Legend of Zelda: Majora's Mask*, built from the
[ZeldaRET decompilation](https://github.com/zeldaret/mm). The game code is compiled to
run natively on the Dreamcast with [KallistiOS](https://github.com/KallistiOS/KallistiOS). The N64's RSP/RDP
graphics are replaced by a display-list interpreter that draws on the PowerVR, and music
and sound effects play on the AICA's hardware voices.

The Dreamcast platform layer started from
[jnmartin84's Ocarina of Time port](https://github.com/jnmartin84/oot-dc).

## Changes for Dreamcast

* **Controls:** A = A, X = B, Y = L (minimap on/off), Start = Start, L trigger = Z, R trigger = R, D-pad =
  C buttons. B is a second C-Left, so items you hold and aim, like the bow, work from a
  face button.
* **Saves** go to the VMU as `MAJORA.SAV` (4 blocks).
* **VMU screen:** hearts, rupees, magic, small keys, and the day and time, alternating with a
  frame-time page and a location page.
* **Bug reports:** the pause screen shows frame times, loads and memory, and a stall or crash
  shows a blue or red report screen (also on the VMU). A photo of either helps.
* **Graphics:** 640x480, drawn by the PowerVR, including the game's extra combiner and
  blender modes, motion blur and the pause-menu backdrop.

Everything builds with your host compiler and the Dreamcast toolchain. There is no N64
build step and no MIPS toolchain.

**No game data is included.** You need your own dump of the game. Only the North
American retail cartridge is supported:

| | |
|---|---|
| Title | The Legend of Zelda: Majora's Mask (USA) |
| Size | 32 MiB (33,554,432 bytes) |
| MD5 (.z64, as dumped) | `2a0a8acb61538235bc1094d297fb6556` |
| SHA-1 (.z64, as dumped) | `d6133ace5afaa0882cf214cf88daba39e266c078` |
| MD5 (already decompressed) | `f46493eaa0628827dbd6ad3ecd8d65d6` |

`.z64`, `.n64` and `.v64` byte orders are all accepted; the checker converts them.

## Requirements

* [KallistiOS](https://github.com/KallistiOS/KallistiOS) 2.2 or newer with its `sh-elf`
  toolchain, under `/opt/toolchains/dc`
* Host packages, Ubuntu 24.04 / Debian:

  ```bash
  sudo apt install gcc g++ make git python3 python3-venv libxml2-dev libpng-dev
  ```

* Host packages, macOS (then type `gmake` wherever this README says `make`):

  ```bash
  xcode-select --install
  brew install make libpng python
  ```

* [mkdcdisc](https://gitlab.com/simulant/mkdcdisc), only for `.cdi` disc images. It needs
  libisofs at run time (Ubuntu: `sudo apt install libisofs6`).
* [SH4ZAM](https://github.com/gyrovorbis/sh4zam) ([sh4zam.com](https://sh4zam.com)), Falco
  Girgis's math library optimized for the SH4, used for the vector and matrix math. It is a
  git submodule in `third_party/sh4zam`, fetched in step 1 below.

The Python packages in `requirements.txt` are installed into a `.venv` by
`pc_tools/dc_extract.sh` the first time it runs.

## Building

1. Get the code:

   ```bash
   git clone https://github.com/EvilFrenchie/mm-dc.git
   cd mm-dc
   git submodule update --init
   ```

2. Copy your ROM dump into the `mm-dc` folder (`.z64`, `.n64` or `.v64`, any file name).

3. Build. Replace `your-dump.z64` with your file's name. The first build takes a while: it
   extracts and converts the game's assets.

   ```bash
   source /opt/toolchains/dc/kos/environ.sh
   python3 pc_tools/dc_check_rom.py your-dump.z64
   pc_tools/dc_extract.sh
   make -f Makefile.dc assets
   make -f Makefile.dc -j8
   make -f Makefile.dc cdi-ode   # unpadded disc image (cdi for padded)
   ```

4. Burn `mm-ode.cdi` to a CD-R, or open it in an emulator.

## Saving

The N64 cartridge's flash is kept in RAM and written to the first VMU as `MAJORA.SAV` (4 blocks)
shortly after the game stops writing. Without a VMU the game still runs, and saves last
until power-off.

## Options

| variable | default | effect |
|---|---|---|
| `DC_DEBUG_INFO` | `1` | pause-screen readout, VMU debug pages and the stall/crash screens, for bug reports; `0` turns them off |
| `DEBUG_FEATURES` | `0` | `1` builds the decomp's debug features |
| `LTO` | `1` | `0` disables link-time optimisation |
| `EXTRA_CFLAGS` | | extra defines, e.g. the `DC_*` test and trace switches in `src/dreamcast/` |

Example: `make -f Makefile.dc DC_DEBUG_INFO=0 cdi-ode`.

## Layout

* `src/dreamcast/`, `src/linux/`: the Dreamcast platform layer (renderer, file loading, audio glue, VMU)
* `src/audio/`, `tools/aica/`: the AICA audio driver and its build-time sample tables
* `pc_tools/`: host-side build and test tools (ROM check, extraction, asset conversion, comparisons)
* `Makefile.dc`: the Dreamcast build
* everything else (`src/`, `include/`, `assets/`, `spec/`, `tools/`) is the decompilation;
  see the [upstream repository](https://github.com/zeldaret/mm) for its documentation

## Credits

* The ZeldaRET team and contributors for the
  [Majora's Mask decompilation](https://github.com/zeldaret/mm), which this is built on.
* jnmartin84 and the original Ocarina of Time Dreamcast port, whose platform layer this
  port started from.
* [KallistiOS](https://github.com/KallistiOS/KallistiOS) and
  [SH4ZAM](https://github.com/gyrovorbis/sh4zam), for their ongoing support of the
  Dreamcast community.

*The Legend of Zelda: Majora's Mask* is a trademark of Nintendo. This project is not
affiliated with or endorsed by Nintendo, and contains no Nintendo game data.
