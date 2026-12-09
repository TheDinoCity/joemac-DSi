/* The DS side: what the parts of source/ share. */
#ifndef DSI_H
#define DSI_H

#include <nds.h>
#include "game.h"

/* main.c */
void fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
extern int frames_shown;                 /* frames committed to the screen */

/* main.c: time per frame (in 33.5 MHz ticks, averaged over the last second) */
enum { PROF_VIDEO, PROF_WAIT, PROF_BOTTOM, PROF_GAME, PROF_N };
extern uint32_t prof_avg[PROF_N];
void prof_add(int which, uint32_t ticks);
static inline uint32_t prof_now(void) { return cpuGetTiming(); }

/* video.c: the top screen, drawn by the DS's 2D engine from the decoded frame */
void video_init(void);
void video_frame(const vdp_frame_t *f);  /* (the vblank hook) */
void video_cycle_view(void);             /* Select: which part of the 224 lines to show */
int  video_view_x(void);                 /* the shown part's left edge in game screen pixels */
int  video_view_y(void);
const uint16_t *video_game_palette(void); /* the game's 64 colours (BGR555) */
extern volatile int vblank_count;

/* input.c */
void input_update(void);                 /* (the frame hook) reads the keys, sets the pads */
extern uint32_t keys_held, keys_down;

/* rewind.c */
void rewind_init(void);
void rewind_safe_point(void);            /* (the safe_point hook) */
int  rewind_active(void);
int  rewind_count(void);
int  rewind_capacity(void);

/* bottom.c: the map and the HUD */
void bottom_init(void);
void bottom_update(void);                /* (from the frame hook) */
void bottom_message(const char *s);

#endif
