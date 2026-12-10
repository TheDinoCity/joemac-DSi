/*
 * Joe & Mac on the DSi: start-up and the game's hooks.
 *
 * The game (joemac-decomp's C, through port/api/game.h) owns the main loop;
 * the DS side works from its three hooks:
 *
 *   vblank      the frame to show: video.c translates it for the 2D engine
 *   frame       each frame's end: the buttons, the bottom screen
 *   safe_point  each frame of the game loop: rewind
 *
 * Sound is off for now (the Mega Drive's sound chips are too much for the
 * DS as they are; see README.md).
 */
#include <fat.h>
#include <nds/arm9/dldi.h>
#include <filesystem.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsi.h"
#include "sound_ipc.h"

/* Where the ROM may be (your own copy; see README.md) */
static const char *const rom_paths[] = {
    "sd:/joemac/baserom.bin",
    "fat:/joemac/baserom.bin",
    "sd:/baserom.bin",
    "fat:/baserom.bin",
    "nitro:/baserom.bin",                  /* local test builds only */
};

static int bottom_ready;

uint32_t prof_avg[PROF_N];
static uint32_t prof_sum[PROF_N];
static long prof_frames;
void prof_add(int which, uint32_t ticks) { prof_sum[which] += ticks; }

static uint32_t t_hooks;                   /* time spent in the hooks since the last frame */
static uint32_t t_last;

void fatal(const char *fmt, ...)
{
    if (!bottom_ready) { consoleDemoInit(); }
    irqClear(IRQ_VBLANK);                  /* (the top screen: off, black) */
    DMA_CR(0) = 0;
    videoSetMode(MODE_0_2D);
    BG_PALETTE[0] = 0;
    va_list ap;
    va_start(ap, fmt);
    printf("\x1b[4;0H");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    for (;;) swiWaitForVBlank();
}

static void on_vblank(const vdp_frame_t *f)
{
    uint32_t t = prof_now();
    video_frame(f);
    t_hooks += prof_since(t);
}

static void on_frame(void)
{
    uint32_t t0 = prof_now();
    input_update();
    sound_frame();
    uint32_t ts = prof_now();
    bottom_update();
    uint32_t t1 = prof_now();
    uint32_t bottom = (uint16_t)(t1 - ts), all = (uint16_t)(t1 - t_last);
    prof_add(PROF_SOUND, (uint16_t)(ts - t0));   /* (the ARM9's part: small, not shown) */
    prof_add(PROF_BOTTOM, bottom);
    t_hooks += (uint16_t)(t1 - t0);
    prof_add(PROF_GAME, all > t_hooks ? all - t_hooks : 0);   /* the rest: the game itself */
    t_hooks = 0;
    t_last = t1;
    if (++prof_frames == 60) {
        for (int i = 0; i < PROF_N; i++) { prof_avg[i] = prof_sum[i] / 60; prof_sum[i] = 0; }
        prof_frames = 0;
    }
}

static void on_safe_point(void)
{
    uint32_t t = prof_now();
    rewind_safe_point();
    t_hooks += prof_since(t);
}

int main(void)
{
    if (isDSiMode()) setCpuClock(true);    /* 134 MHz */
    bottom_init();
    bottom_ready = 1;
    printf("Joe & Mac (DSi port)\n\n");

    /* the ARM7 (ours: arm7/): up, and its FIFO thread answering (what
     * starts the sound) - shown, to tell what's wrong if not */
    int up = 0, answers = 0;
    for (int i = 0; i < 60 && !up; i++) {
        if (fifoCheckValue32(FIFO_SOUND_IPC)) up = fifoGetValue32(FIFO_SOUND_IPC) == SND_ARM7_HELLO;
        else swiWaitForVBlank();
    }
    if (up) {
        fifoSendValue32(FIFO_SOUND_IPC, SND_PING);
        for (int i = 0; i < 60 && !answers; i++) {
            if (fifoCheckValue32(FIFO_SOUND_IPC)) answers = fifoGetValue32(FIFO_SOUND_IPC) == SND_PONG;
            else swiWaitForVBlank();
        }
    }
    printf("ARM7: %s\n", !up ? "not up!" : answers ? "up, answering" : "up, NOT answering!");
    /* (and where it got to: see arm7/main.c) */
    unsigned seen = 0;
    for (int i = 0; i < 60; i++) { seen |= 1u << (REG_IPC_SYNC & 15); swiWaitForVBlank(); }
    printf("ARM7 states:");
    for (int v = 0; v < 16; v++) if (seen >> v & 1) printf(" %X", v);
    printf("\n%s\n", _LIBNDS_STRING);
    /* the card's driver (DLDI) on the ARM9: it's only read here, at the
     * start, and this keeps the ARM7 out of it */
    dldiSetMode(DLDI_MODE_ARM9);
    printf("Reading the SD card...\n");

    int fat = fatInitDefault();
    int nitro = nitroFSInit(NULL);
    const char *path = NULL;
    for (unsigned i = 0; i < sizeof rom_paths / sizeof *rom_paths && !path; i++) {
        if (!fat && rom_paths[i][0] != 'n') continue;
        if (!nitro && rom_paths[i][0] == 'n') continue;
        FILE *f = fopen(rom_paths[i], "rb");
        if (f) { fclose(f); path = rom_paths[i]; }
    }
    if (!path)
        fatal("No ROM found.\n\nPut your Joe & Mac (Genesis,\nUSA) ROM on the SD card as\n  /joemac/baserom.bin");
    printf("%s\n", path);
    if (!game_load_rom(path)) fatal("Couldn't read %s", path);

    setenv("Z80_SOLO", "1", 1);            /* the sound driver's C alone (no rolling back) */
    game_software_render(0);               /* (the DS draws it: video.c) */
    rewind_init();
    video_init();
    sound_init();
    consoleClear();
    bottom_show_mode();

    TIMER2_DATA = 0;
    TIMER2_CR = TIMER_ENABLE | TIMER_DIV_64;
    t_last = prof_now();
    game_hooks_t hooks = { on_frame, on_vblank, on_safe_point };
    game_run(&hooks);                      /* never returns */
    return 0;
}
