/*
 * Sound: the game's sound chips, from the writes its sound driver makes.
 *
 * The runtime keeps the writes (game_audio_events) with their times, a
 * frame's at a time. Here, at the end of each frame:
 *
 *   YM2612 (FM, and the DAC's samples): the writes go to the ARM7, a packet
 *     a frame with the sample each falls at (common/sound_ipc.h). The ARM7
 *     synthesises them (arm7/ym.arm.c) and plays the stream, so none of that
 *     takes the game's time.
 *   PSG (SN76489): the DS has the same kind of thing - square waves
 *     (channels 8-10) and noise (14; periodic noise as a 12.5% square on
 *     11) - so it plays on those, set at the end of each frame.
 *
 * Quiet while rewinding; after, the YM2612 starts again from its registers.
 */
#include <malloc.h>
#include <stddef.h>
#include <string.h>
#include "dsi.h"
#include "sound_ipc.h"

#define Z80_CLOCK 3579545
#define PSG_MAX 18                     /* a PSG channel's loudest (of 127), against the FM's */

static snd_shared_t *sh;               /* (cached: the packets) */
static snd_shared_t *shu;              /* (uncached: head, tail, busy) */
static uint64_t frac;                  /* (what's left of a sample, carried) */
static int muted;
static int need_load;                 /* (the registers to the ARM7 with the next packet) */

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
    sh = memalign(32, sizeof *sh);
    if (!sh) fatal("No memory for the sound.");
    memset(sh, 0, sizeof *sh);
    DC_FlushRange(sh, sizeof *sh);
    shu = memUncached(sh);
    fifoSendAddress(FIFO_SOUND_IPC, sh);       /* (the ARM7 starts the stream) */
    memset(&psg, 0, sizeof psg);
    for (int c = 0; c < 4; c++) psg.vol[c] = 15;
    /* the PSG's: squares, noise, the square for periodic noise; all silent */
    for (int k = 0; k < 5; k++) {
        if (k == 3) soundPlayNoiseChannel(psg_channel[k], 1000, 0, 64);
        else soundPlayPSGChannel(psg_channel[k], k == 4 ? DutyCycle_12 : DutyCycle_50, 1000, 0, 64);
        psg_set[k].freq = 1000; psg_set[k].vol = 0;
    }
    game_audio_events(1);
}

uint32_t sound_arm7_busy(void)
{
    return shu ? shu->busy : 0;
}

uint32_t sound_arm7_half(void)
{
    return shu ? shu->half_packets : 0;
}

/* ---- each frame ---- */
static game_sound_event_t ev[2048];

void sound_frame(void)
{
    uint32_t span;
    int n = game_audio_take(ev, sizeof ev / sizeof *ev, &span);

    int was_muted = muted;
    muted = rewind_active();
    if (was_muted && !muted) need_load = 1;

    /* the frame's samples: its time at SND_RATE (game time: the ARM7 stretches it) */
    uint64_t num = (uint64_t)span * 33513982ull + frac;    /* (span * SND_RATE / Z80_CLOCK, exactly) */
    int samples = (int)(num / ((uint64_t)Z80_CLOCK * SND_TIMER_TICKS));
    frac = num % ((uint64_t)Z80_CLOCK * SND_TIMER_TICKS);
    if (samples > YM_MAX_SAMPLES) samples = YM_MAX_SAMPLES;

    if (muted) shu->mute = 1;
    uint32_t head = shu->head;
    snd_packet_t *p = NULL;
    if (muted) ;                                             /* (no packets: silence) */
    else if (head - shu->tail < SND_PACKETS) p = &sh->pk[head % SND_PACKETS];
    else shu->dropped++;                                     /* (the ARM7 is behind) */

    /* the YM2612's writes, at their samples; the PSG's straight to it */
    int nw = 0;
    /* (samples a cycle, 16.16: one division a frame; t * scale < samples << 16) */
    uint32_t scale = span ? (uint32_t)(((uint64_t)samples << 16) / span) : 0;
    for (int i = 0; i < n; i++) {
        if (ev[i].kind >= 4) { psg_write(ev[i].v); continue; }
        if (!p || nw == SND_MAX_WRITES) continue;
        uint32_t at = (ev[i].t * scale) >> 16;
        p->w[nw].at = (uint16_t)(at > (uint32_t)samples ? (uint32_t)samples : at);
        p->w[nw].port = ev[i].kind;
        p->w[nw].v = ev[i].v;
        nw++;
    }
    if (p) {
        p->samples = (uint16_t)samples;
        p->nw = (uint16_t)nw;
        p->load = (uint8_t)need_load;
        need_load = 0;
        if (p->load) {
            memcpy(p->regs, game_ym_registers(0), 256);
            memcpy(p->regs + 256, game_ym_registers(1), 256);
        }
        DC_FlushRange(p, offsetof(snd_packet_t, w) + (size_t)nw * sizeof *p->w);
        shu->head = head + 1;
        shu->mute = 0;                                       /* (after: the registers' packet first) */
    }
    psg_update();
}
