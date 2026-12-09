/*
 * The DS's buttons as the Mega Drive pad (player 1).
 *
 *   D-pad  D-pad            B  C (jump)           Start   Start
 *   A      B (fire)         Y  A (big jump)       X       B (fire)
 *   L      rewind (held)    Select  the view: scaled, 1:1 following, top, middle, bottom
 *   R      the map: following the player, or the whole stage
 */
#include "dsi.h"

uint32_t keys_held, keys_down;

#ifdef AUTOPLAY
/* A test build (make AUTOPLAY=1 [STAGE=n]): plays by itself - through the
 * title and the menus (as port/tests/scene2.txt does), then right, jumping
 * and firing - so it can be watched in an emulator without input. */
#include "md.h"
static uint32_t autoplay(uint32_t held)
{
    static const struct { int at, len; uint32_t keys; } steps[] = {
        { 300, 6, KEY_START }, { 446, 6, KEY_START }, { 512, 6, KEY_START },
        { 818, 6, KEY_START },
    };
    long f = game_frames();
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++)
        if (f >= steps[i].at && f < steps[i].at + steps[i].len) return held | steps[i].keys;
#ifdef AUTOPLAY_STAGE
    if (f == 1020) { wr16(0xFF2242, AUTOPLAY_STAGE); wr16(0xFF223E, 0xFFFF); }
    if (f >= 1320 && f < 1324) return held | KEY_START;
    if (f >= 1520 && f < 1524) return held | KEY_START;
    if (f < 1600) return held;
#endif
    if (f < 1100) return held;
#ifdef AUTOPLAY_FOLLOW
    if (f >= 1150 && f < 1152) held |= KEY_SELECT;   /* (the 1:1 view, following the player) */
#endif
    static int rewound;                        /* L for a while, once (rewind's test) */
    if (f >= 1800 && rewound < 150) { rewound++; return held | KEY_L; }
    held |= KEY_RIGHT;
    if ((f & 63) < 20) held |= KEY_B;
    if ((f & 15) < 3) held |= KEY_A;
    return held;
}
#endif

void input_update(void)
{
    scanKeys();
    keys_held = keysHeld();
#ifdef AUTOPLAY
    keys_held = autoplay(keys_held);
#endif
    static uint32_t was;
    keys_down = keys_held & ~was;              /* (pressed since the last frame) */
    was = keys_held;
    uint16_t pad = 0;
    if (keys_held & KEY_UP) pad |= GAME_BTN_UP;
    if (keys_held & KEY_DOWN) pad |= GAME_BTN_DOWN;
    if (keys_held & KEY_LEFT) pad |= GAME_BTN_LEFT;
    if (keys_held & KEY_RIGHT) pad |= GAME_BTN_RIGHT;
    if (keys_held & (KEY_A | KEY_X)) pad |= GAME_BTN_B;
    if (keys_held & KEY_B) pad |= GAME_BTN_C;
    if (keys_held & KEY_Y) pad |= GAME_BTN_A;
    if (keys_held & KEY_START) pad |= GAME_BTN_START;
    if (rewind_active()) pad = 0;
    game_set_pads(pad, 0);
    if (keys_down & KEY_SELECT) video_cycle_view();
}
