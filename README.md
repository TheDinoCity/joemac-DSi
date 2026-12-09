# Joe & Mac — DSi port

*Joe & Mac: Caveman Ninja* (Sega Genesis, USA) running natively on the
Nintendo DSi, built from the decompiled C in
[joemac-decomp](https://github.com/TheDinoCity/joemac-decomp). The top screen
plays the game. The bottom screen shows a map of the whole stage and the HUD.
Hold L to rewind.

This isn't an emulator. Every routine of the game is C, compiled for the
DSi's ARM9. The Mega Drive's video chip is translated each frame into the
DS's own 2D hardware: backgrounds, sprites and palettes.

**No ROM data is in this repository or in its builds.** The game reads your
own dump from the SD card when it starts.

## What you need

- A DSi (or a DS: it runs, but slower and with less rewind; see
  [Status](#status)) with a homebrew launcher (TWiLight Menu++, hiyaCFW, ...).
- Your dump of the cartridge, the one joemac-decomp describes:
  `Joe & Mac Caveman Ninja (U) [!].gen`, 1,048,576 bytes, SHA1
  `d238ecdbc76affb0b92946a1ee984399b6e8fe27`.
- To build: [BlocksDS](https://blocksds.skylyrac.net/) (its Wonderful
  toolchain and `blocksds-toolchain` package) and Python 3.

## Building

```sh
git clone --recursive git@github.com:TheDinoCity/joemac-DSi.git
cd joemac-DSi
make                     # -> joemac.nds
```

The submodule's address is relative, so it is fetched the same way as this
repository: over SSH here, or over HTTPS if you clone with an `https://`
address.

`BLOCKSDS` and `WONDERFUL_TOOLCHAIN` default to the usual install places
(`/opt/blocksds/core`, `/opt/wonderful`). `make DECOMP=../joemac-decomp`
builds against another checkout of the decompilation instead of the
submodule.

## Running

Copy `joemac.nds` anywhere on the SD card, and your ROM to
**`/joemac/baserom.bin`**. The game also looks for `/baserom.bin`, on the
DSi's SD card (`sd:`) or a flashcart's (`fat:`).

| DSi | Game |
|---|---|
| D-pad | D-pad |
| B | C (jump) |
| A or X | B (attack) |
| Y | A (big jump) |
| Start | Start |
| **L** (hold) | rewind |
| **Select** | which part of the 320x224 screen to show: following the player, top, middle, bottom |
| **R** | the map's zoom: whole stage, 2x, 4x |

The DS screen is 256x192 and the Genesis one is 320x224, so the top screen
shows a window of the game that follows the player. The bottom screen's
map draws a green frame around what the top screen shows.

## How it works

joemac-decomp provides the game: `port/decomp` (the 68000 code as C),
`port/zdecomp` (the Z80 sound driver as C), the runtime they run on
(`port/runtime`: 64 KB of work RAM, the VDP's VRAM and registers, the Z80
bus) and a small API for front ends (`port/api/game.h`). This repository is
the DS side, in `source/`:

| File | |
|---|---|
| `main.c` | Start-up: finds and loads the ROM, then hands over to the game (`game_run`), which calls back three hooks |
| `video.c` | The top screen. Each frame (`vdp_frame_t`) becomes four text backgrounds (plane A/B x high/low priority), sprites and palettes. A per-plane tile cache maps the Genesis's 2048 tile numbers onto the DS's 1024. Only cells whose name table entries the game rewrote are rebuilt. Line scroll comes from HBlank DMA. Everything is built in RAM and copied at VBlank |
| `bottom.c` | The bottom screen: the stage map (`game_level_map`) as an 8-bit bitmap, with the players, enemies, items and the view as dots and a frame, plus a text HUD |
| `rewind.c` | Snapshots of the whole machine (`game_state_save`) every 8 frames into a ring. Holding L restores them in reverse |
| `input.c` | The buttons, and `AUTOPLAY` (below) |
| `stubs.c` | What the runtime has that the DS build leaves out: no 68000 interpreter (every routine is C), no checker tables |

The runtime is built with `MD_LEAN`, which shrinks the checker's and the
PC tools' buffers. The sound driver runs in solo mode: its C alone, never
rolled back.

### Test builds

`make clean && make AUTOPLAY=1` builds a version that plays by itself:
through the title and the menus, then right, jumping and attacking, with
one long rewind. `STAGE=n` warps to stage n first. That's for watching it
in an emulator without input (desmume runs it in DS mode). For a local
build with the ROM inside, put it in `nitrofs/baserom.bin`. That folder is
git-ignored: never share such a build.

The bottom line of the bottom screen shows the time a frame takes, in
microseconds: `g` the game, `v` building the top screen, `b` the bottom
screen, `w` waiting for the display.

## Status

- **Video**: done. Planes, priorities, sprites (padded to the DS's sizes),
  palettes, line scroll, the window (written into plane A) and blanking all
  work. Column vscroll, which only the first boss uses, takes the column
  under the middle of the view.
- **Speed**: in desmume's DS mode (67 MHz) a frame takes ~15–20 ms of game
  plus ~2.5 ms of video, which comes to ~45–50 fps. The DSi's ARM9 runs at
  twice that clock (`setCpuClock(true)`), which should be full speed, but
  that still needs confirming on hardware.
- **Rewind**: 48 snapshots (~6.5 s) on a DSi, 4 on a DS. Snapshots are
  ~140 KB each, uncompressed.
- **Sound**: off. The game still drives its sound driver, so timing is the
  original's, but nothing is played. Next: the YM2612 and PSG are too heavy
  to emulate on the ARM7 as they are, so this needs a cheaper synth or
  something in between.

## Licensing

MIT, as joemac-decomp. *Joe & Mac* is © Data East. This project contains
none of the game's data.
