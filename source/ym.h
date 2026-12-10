/* The YM2612 (FM) synthesis: ym.c */
#ifndef YM_H
#define YM_H

#include <nds.h>

void ym_init(double rate);                          /* output samples a second */
void ym_reset(void);
void ym_write(int port, uint8_t v);                 /* port 0-3: part 0/1 address, data */
void ym_load(const uint8_t *part0, const uint8_t *part1);   /* all the registers again (keys off) */
void ym_render(int16_t *left, int16_t *right, int n);

/* a frame's writes (at: the sample each falls at, in order), and its samples */
typedef struct { uint16_t at; uint8_t port, v; } ym_write_t;
#define YM_MAX_SAMPLES 1024
void ym_run(const ym_write_t *w, int nw, int16_t *left, int16_t *right, int samples);

#endif
