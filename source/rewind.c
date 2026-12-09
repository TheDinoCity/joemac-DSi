/*
 * Rewind: hold L. A snapshot of the whole machine (game_state_save) every
 * SPACING frames into a ring; while L is held, each frame goes back one
 * snapshot, so time runs backwards at SPACING times normal speed.
 *
 * Snapshots can only be taken and restored at the game's safe point (the
 * start of a frame of its main loop), which is what the safe_point hook is.
 * A snapshot is ~140 KB: the DSi's 16 MB holds a lot more of them than the
 * DS's 4 MB.
 */
#include <stdlib.h>
#include "dsi.h"

#define SPACING 8

static uint8_t **ring;
static int cap, head, count, tick;
static size_t size;
static int active;

void rewind_init(void)
{
    size = game_state_size();
    int want = isDSiMode() ? 48 : 4;          /* ~6.7 MB / ~0.6 MB */
    ring = calloc((size_t)want, sizeof *ring);
    if (!ring) return;
    /* (leaving some memory for everything else: the map, the console...) */
    void *spare = malloc(256 * 1024);
    for (cap = 0; cap < want; cap++)
        if (!(ring[cap] = malloc(size))) break;
    free(spare);
}

int rewind_active(void) { return active; }
int rewind_count(void) { return count; }
int rewind_capacity(void) { return cap; }

void rewind_safe_point(void)
{
    active = (keys_held & KEY_L) && count > 0;
    if (active) {
        int i = (head + cap - 1) % cap;
        game_state_load(ring[i]);
        if (count > 1) { head = i; count--; }   /* (the oldest one stays) */
        tick = 0;
        return;
    }
    if (!cap || ++tick < SPACING) return;
    tick = 0;
    game_state_save(ring[head]);
    head = (head + 1) % cap;
    if (count < cap) count++;
}
