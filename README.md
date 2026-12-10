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

While it starts, the bottom screen says whether the ARM7 (which plays the
FM) is up and answering, and how far it got, then reads the ROM. If our ARM7
gives trouble, `make clean && make ARM7=default` builds with BlocksDS's own
ARM7 instead: no FM, but the rest (the PSG too) is the same. A flashcart's SD card is read
by its driver on the ARM9, even if the driver could run on the ARM7.

| DSi | Game |
|---|---|
| D-pad | D-pad |
| B | C (jump) |
| A or X | B (attack) |
| Y | A (big jump) |
| Start | Start |
| **L** (hold) | rewind |
| **Select** | the view: the whole screen scaled (the start), then 1:1 following the player, 1:1 top, middle, bottom |
| **R** | the map: filling its area and following the player (the start), or the whole stage |

The DS screen is 256x192 and the Genesis one is 320x224. The scaled view
shrinks the whole screen to fit (dropping 1 column in 5 and 1 line in 7);
the 1:1 views show a 256x192 window of it, sharp but cut at the edges.

The bottom screen has a card per player (score, lives, health bar), the
stage's map with the players (white, cyan), enemies (red) and items
(yellow) as dots and a green frame around what the top screen shows, and a
line with the mode the console runs it in (DSi mode, 134 MHz, is the fast
one; a launcher can start it in DS mode instead), and a status line: the stage, frames a second (the game's / shown: fewer shown
means frames skipped) and the time a frame takes in ms (`g` the game, `v`
building the top screen, `b` the bottom screen; from 10 ms whole ms), and
`s` the ARM7's time synthesising the FM per 60th of a second (`h` instead
of `s`: it fell behind and went to half rate for a while).

## How it works

joemac-decomp provides the game: `port/decomp` (the 68000 code as C),
`port/zdecomp` (the Z80 sound driver as C), the runtime they run on
(`port/runtime`: 64 KB of work RAM, the VDP's VRAM and registers, the Z80
bus) and a small API for front ends (`port/api/game.h`). This repository is
the DS side: the ARM9's in `source/`, the ARM7's in `arm7/`, what both use in `common/`:

| File | |
|---|---|
| `main.c` | Start-up: finds and loads the ROM, then hands over to the game (`game_run`), which calls back three hooks |
| `video.c` | The top screen, drawn by the DS's 2D hardware from each frame (`vdp_frame_t`): no pixel drawing. 1:1: four text backgrounds (plane A/B x high/low priority) and sprites. Scaled: the planes' low cells on the two affine backgrounds (8-bit tiles, extended palettes), shrunk by the hardware; their high cells (under 10%) and the sprites shrunk in software onto the same grid (columns 4 mod 5 and lines 6 mod 7 left out, so a big sprite's pieces still meet), kept in a small cache, and shown as plain sprites. A per-plane tile cache maps the Genesis's 2048 tile numbers onto the DS's 1024, and only cells whose name table entries the game rewrote are rebuilt. Line scroll by HBlank DMA. Built in RAM, copied at VBlank; a frame that falls behind is skipped (the game keeps its speed) |
| `bottom.c` | The bottom screen: the players' cards, the stage map (`game_level_map`) as an 8-bit bitmap with sprites for the dots and the view's frame, and the status line |
| `sound.c` | The sound: each frame, the sound chips' writes from the runtime (`game_audio_take`, timestamped in Z80 cycles). The YM2612's go to the ARM7 as a packet per frame, each write with its sample (`common/sound_ipc.h`: a queue in main RAM). The PSG plays on the DS's own PSG channels (three squares; noise; periodic noise as a 12.5% square). Silent while rewinding |
| `arm7/main.c` | The ARM7's program: libnds's usual ARM7 work, plus the FM. It plays a stereo stream (two DS channels looping a 4096-sample ring at 26.6 kHz) and renders packets to stay ~45 ms ahead of the playing (a timer counts the samples played), stretching them by up to 3%. If the game runs slow it carries on without packets (notes hold); if the ARM7 itself falls behind, it renders at half rate for a while |
| `arm7/ym.arm.c` | The YM2612: six channels of four operators, the eight algorithms, feedback, the envelopes on the chip's rate tables, the LFO, channel 3's special mode, and the DAC. In blocks of 16 samples (0.6 ms): writes take effect at the start of their block, except the DAC's, which keep their samples. No SSG-EG, no floating point (the ARM7 has none). Also builds on a PC, for comparing against Nuked-OPN2 |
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

`FOLLOW=1` (with `AUTOPLAY=1`) switches to the 1:1 view as it starts
playing.

## Status

- **Video**: done, both views. Planes, priorities, sprites, palettes, line
  scroll, the window (written into plane A) and blanking all work. Column
  vscroll, which only the first boss uses, takes the column under the
  middle of the view.
- **Speed**: full speed on a DSi in the 1:1 view. In desmume's DS mode
  (67 MHz) a frame takes ~15–20 ms of game plus ~2.5 ms (1:1) or ~4.5 ms
  (scaled; ~10.5 ms with the first boss's many sprites) of video; the DSi
  runs at twice that clock.
- **Rewind**: 48 snapshots (~6.5 s) on a DSi, 4 on a DS. Snapshots are
  ~140 KB each, uncompressed.
- **Sound**: YM2612 (FM and DAC) and PSG. Against Nuked-OPN2 on the same
  writes (a PC harness, the first 50 s of play): the same notes and
  envelopes (envelope correlation 0.985), quieter by ~0.64 (only the mix
  level). The FM runs on the ARM7, so it costs the game nothing. In
  desmume the ARM7 manages full rate in stage 1 (5–16 ms of each 16.7 ms)
  but drops to half rate for the busier title music; desmume's ARM7 seems
  ~2× slower than the real one, so a DS should do better.

## Licensing

MIT, as joemac-decomp. *Joe & Mac* is © Data East. This project contains
none of the game's data.
