/*
 * Sound: the game's sound chips, from the writes its sound driver makes.
 *
 * The runtime keeps the writes (game_audio_events) with their times, a
 * frame's at a time. Here, at the end of each frame:
 *
 *   YM2612 (FM, and the DAC's samples): synthesised on the ARM9 (ym.c), the
 *     writes at their times (to 0.6 ms; the DAC's exactly), into two looping buffers (left, right) that two of
 *     the DS's sound channels play at RATE. A timer on the ARM9 counts the
 *     samples played at the same rate (its reload is exactly twice the
 *     sound channels'), and the writing keeps about two frames ahead,
 *     stretching a frame's samples by up to 3% to stay there.
 *   PSG (SN76489): the DS has the same kind of thing - square waves
 *     (channels 8-10) and noise (14; periodic noise as a 12.5% square on
 *     11) - so it plays on those, set at the end of each frame.
 *
 * Quiet while rewinding; after, the YM2612 starts again from its registers.
 */
#include <string.h>
#include "dsi.h"
#include "ym.h"

#define Z80_CLOCK 3579545
#define RING 4096                      /* samples (a power of 2): 154 ms */
#define TIMER_TICKS 1260               /* bus clocks a sample: the sound channels' 630 at half the clock */
#define RATE (33513982.0 / TIMER_TICKS)   /* 26598 Hz */
#define AHEAD 960                      /* samples to keep written ahead (~2 frames) */
#define PSG_MAX 18                     /* a PSG channel's loudest (of 127), against the FM's */

static int16_t ring_l[RING] __attribute__((aligned(32)));
static int16_t ring_r[RING] __attribute__((aligned(32)));
static uint32_t written;               /* samples written (from the start) */
static uint32_t played;                /* samples played, as the timer has it */
static uint16_t timer_was;
static uint64_t frac;                  /* (what's left of a sample, carried) */
static int muted;

/* ---- the PSG ---- */
static struct {
    uint16_t period[3];
    uint8_t vol[4];                    /* attenuation: 15 off */
    uint8_t noise;                     /* bit 2: white; 0-1: rate */
    uint8_t latch;
} psg;
static struct { int freq, vol; } psg_set[5];   /* what the DS channels have: 3 squares, noise, periodic */
static const uint8_t psg_channel[5] = { 8, 9, 10, 14, 11 };

static void psg_write(uint8_t v)
{
    if (v & 0x80) psg.latch = (v >> 4) & 7;
    int c = psg.latch >> 1;
    if (psg.latch & 1) psg.vol[c] = v & 15;
    else if (c == 3) psg.noise = v & 7;
    else if (v & 0x80) psg.period[c] = (uint16_t)((psg.period[c] & 0x3F0) | (v & 15));
    else psg.period[c] = (uint16_t)((psg.period[c] & 15) | (v & 0x3F) << 4);
}

static int psg_volume(int att)         /* 2 dB a step */
{
    static const uint8_t f[16] = { 255, 203, 161, 128, 102, 81, 64, 51, 40, 32, 26, 20, 16, 13, 10, 0 };
    return PSG_MAX * f[att & 15] / 255;
}

static void psg_set_channel(int k, int freq, int vol)
{
    if (freq != psg_set[k].freq) { soundSetFreq(psg_channel[k], (u16)freq); psg_set[k].freq = freq; }
    if (vol != psg_set[k].vol) { soundSetVolume(psg_channel[k], (u8)vol); psg_set[k].vol = vol; }
}

static void psg_update(void)
{
    /* squares: the DS's PSG channels step through 8 a period: freq * 8 */
    for (int c = 0; c < 3; c++) {
        int n = psg.period[c], vol = muted ? 0 : psg_volume(psg.vol[c]);
        if (n < 14) { vol = 0; n = 14; }      /* (DC, or above 8 kHz) */
        psg_set_channel(c, Z80_CLOCK * 8 / 32 / n, vol);
    }
    /* noise: the shift register steps at clock/16/N/2 (N 16, 32, 64, or square 3's) */
    int n = (psg.noise & 3) == 3 ? psg.period[2] : 16 << (psg.noise & 3);
    if (n < 1) n = 1;
    int rate = Z80_CLOCK / 32 / n;
    if (rate < 1) rate = 1;
    int vol = muted ? 0 : psg_volume(psg.vol[3]);
    if (psg.noise & 4) { psg_set_channel(3, rate, vol); psg_set_channel(4, psg_set[4].freq, 0); }
    else { psg_set_channel(3, rate, 0); psg_set_channel(4, rate * 8 / 16 > 0 ? rate * 8 / 16 : 1, vol); }
}

/* ---- set up ---- */
void sound_init(void)
{
    soundEnable();
    ym_init(RATE);
    memset(ring_l, 0, sizeof ring_l);
    memset(ring_r, 0, sizeof ring_r);
    DC_FlushAll();
    memset(&psg, 0, sizeof psg);
    for (int c = 0; c < 4; c++) psg.vol[c] = 15;
    /* the stream: two channels, left and right, looping */
    soundPlaySampleChannel(0, ring_l, SoundFormat_16Bit, sizeof ring_l, (u16)(RATE + 0.5), 127, 0, true, 0);
    soundPlaySampleChannel(1, ring_r, SoundFormat_16Bit, sizeof ring_r, (u16)(RATE + 0.5), 127, 127, true, 0);
    /* the count of samples played: timer 0 at the sample rate, timer 1 counting it */
    TIMER0_CR = 0; TIMER1_CR = 0;
    TIMER0_DATA = (u16)(65536 - TIMER_TICKS);
    TIMER1_DATA = 0;
    TIMER1_CR = TIMER_ENABLE | TIMER_CASCADE;
    TIMER0_CR = TIMER_ENABLE | TIMER_DIV_1;
    timer_was = 0; played = 0;
    written = AHEAD;
    /* the PSG's: squares, noise, the square for periodic noise; all silent */
    for (int k = 0; k < 5; k++) {
        if (k == 3) soundPlayNoiseChannel(psg_channel[k], 1000, 0, 64);
        else soundPlayPSGChannel(psg_channel[k], k == 4 ? DutyCycle_12 : DutyCycle_50, 1000, 0, 64);
        psg_set[k].freq = 1000; psg_set[k].vol = 0;
    }
    game_audio_events(1);
}

/* ---- each frame ---- */
static game_sound_event_t ev[2048];
static ym_write_t yw[2048];
static int16_t buf_l[YM_MAX_SAMPLES], buf_r[YM_MAX_SAMPLES];

static void put(const int16_t *l, const int16_t *r, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t k = (written + i) & (RING - 1);
        ring_l[k] = l[i]; ring_r[k] = r[i];
    }
    /* (the sound hardware reads main RAM itself: out of the cache with it) */
    uint32_t a = written & (RING - 1), b = (written + n) & (RING - 1);
    if (a < b) { DC_FlushRange(&ring_l[a], n * 2); DC_FlushRange(&ring_r[a], n * 2); }
    else { DC_FlushRange(ring_l, sizeof ring_l); DC_FlushRange(ring_r, sizeof ring_r); }
    written += n;
}

void sound_frame(void)
{
    uint32_t span;
    int n = game_audio_take(ev, sizeof ev / sizeof *ev, &span);

    uint16_t t = TIMER1_DATA;
    played += (uint16_t)(t - timer_was);
    timer_was = t;

    int was_muted = muted;
    muted = rewind_active();
    if (was_muted && !muted) ym_load(game_ym_registers(0), game_ym_registers(1));

    /* the frame's samples: its time at RATE, stretched a little to keep AHEAD written */
    uint64_t num = (uint64_t)span * 33513982ull + frac;    /* (span * RATE / Z80_CLOCK, exactly) */
    int samples = (int)(num / ((uint64_t)Z80_CLOCK * TIMER_TICKS));
    frac = num % ((uint64_t)Z80_CLOCK * TIMER_TICKS);
    int fill = (int)(written - played);
    if (fill < 0 || fill > RING - 1100) {                    /* (behind, or far ahead: start again) */
        written = played + AHEAD;
        fill = AHEAD;
    }
    int adjust = (AHEAD - fill) / 8, lim = samples / 32 + 1;
    samples += adjust < -lim ? -lim : adjust > lim ? lim : adjust;
    if (samples > (int)(sizeof buf_l / sizeof *buf_l)) samples = sizeof buf_l / sizeof *buf_l;
    if (samples < 0) samples = 0;

    /* the YM2612's writes, at their samples; the PSG's straight to it */
    int nw = 0;
    /* (samples a cycle, 16.16: one division a frame; t * scale < samples << 16) */
    uint32_t scale = span ? (uint32_t)(((uint64_t)samples << 16) / span) : 0;
    for (int i = 0; i < n; i++) {
        if (ev[i].kind >= 4) { psg_write(ev[i].v); continue; }
        uint32_t at = (ev[i].t * scale) >> 16;
        yw[nw].at = (uint16_t)(at > (uint32_t)samples ? (uint32_t)samples : at);
        yw[nw].port = ev[i].kind;
        yw[nw].v = ev[i].v;
        nw++;
    }
    ym_run(yw, nw, buf_l, buf_r, samples);
    if (muted) { memset(buf_l, 0, samples * 2); memset(buf_r, 0, samples * 2); }
    put(buf_l, buf_r, samples);
    psg_update();
}
