/* The DS side: what the parts of source/ share. */
#ifndef DSI_H
#define DSI_H

#include <nds.h>
#include "game.h"

/* main.c */
void fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
extern int frames_shown;                 /* frames committed to the screen */

/* main.c: time per frame, averaged over the last second, in ticks of a
 * free-running 16-bit timer (33.5 MHz / 64 = 524 kHz: it wraps every 125 ms,
 * so a time is taken with prof_since) */
enum { PROF_VIDEO, PROF_WAIT, PROF_BOTTOM, PROF_GAME, PROF_IRQ, PROF_SOUND, PROF_N };
extern uint32_t prof_avg[PROF_N];
void prof_add(int which, uint32_t ticks);
static inline uint32_t prof_now(void) { return TIMER2_DATA; }
static inline uint32_t prof_since(uint32_t t) { return (uint16_t)(TIMER2_DATA - t); }
#define PROF_MS10(t) ((int)((t) * 10 / 524))   /* ticks to tenths of a millisecond */

/* video.c: the top screen, drawn by the DS's 2D engine from the decoded frame */
void video_init(void);
void video_frame(const vdp_frame_t *f);  /* (the vblank hook) */
void video_cycle_view(void);             /* Select: all of it scaled, following the player, top, middle, bottom */
int  video_view_x(void);                 /* the shown part's left edge in game screen pixels */
int  video_view_y(void);
int  video_view_w(void);                 /* its size in game screen pixels */
int  video_view_h(void);
const uint16_t *video_game_palette(void); /* the game's 64 colours (BGR555) */
extern volatile int vblank_count;

/* sound.c */
void sound_init(void);
void sound_frame(void);                  /* (from the frame hook) the frame's sound */
uint32_t sound_arm7_busy(void);          /* the ARM7's synthesis so far, bus clocks (wraps) */
uint32_t sound_arm7_half(void);          /* packets it made at half rate (behind) so far */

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
void bottom_show_mode(void);
void bottom_update(void);                /* (from the frame hook) */
void bottom_message(const char *s);

#endif
