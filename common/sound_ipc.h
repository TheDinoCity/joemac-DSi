/*
 * The sound, between the ARM9 and the ARM7.
 *
 * The ARM9 runs the game, and with it the sound driver; the ARM7 synthesises
 * the YM2612 (arm7/ym.arm.c) and plays it. They share one snd_shared_t in main
 * RAM (the ARM9 allocates it and sends its address on FIFO_SOUND_IPC):
 *
 *   packets: a game frame each, the YM2612's writes with the sample each
 *     falls at. The ARM9 fills pk[head % SND_PACKETS] (through its cache,
 *     flushed) and then counts head up; the ARM7 renders them in order and
 *     counts tail up.
 *   ring_l/ring_r: the stream, which the ARM7 writes and two of the DS's
 *     sound channels play, looping.
 *   mute: while rewinding, silence: the ARM9 sends no packets, the ARM7
 *     drops any left and plays nothing.
 *   busy: the ARM7's time spent synthesising, in bus clocks (33.5 MHz), a
 *     running total for the ARM9 to show.
 *
 * The ARM9 reads and writes head, tail, and busy through the uncached mirror
 * of main RAM (the ARM7 has no cache).
 */
#ifndef SOUND_IPC_H
#define SOUND_IPC_H

#include <stdint.h>
#include "ym.h"

#define FIFO_SOUND_IPC FIFO_USER_01
#define SND_ARM7_HELLO 0x4A4D3707        /* (the ARM7, once up, on FIFO_SOUND_IPC) */
#define SND_PING 0x4A4D5049              /* (the ARM9 asks; the ARM7's FIFO thread answers SND_PONG) */
#define SND_PONG 0x4A4D504F

#define SND_TIMER_TICKS 1260              /* bus clocks a sample (the sound channels' 630, at half the clock) */
#define SND_CLOCK 33513982                /* the bus clock */
#define SND_RATE (SND_CLOCK / SND_TIMER_TICKS)    /* 26598 Hz (26598.4) */
#define SND_RING 4096                     /* samples (a power of 2): 154 ms */
#define SND_PACKETS 16
#define SND_MAX_WRITES 1536               /* a frame's (the busiest seen: ~700) */

typedef struct {
    uint16_t samples;                     /* the frame's length at SND_RATE (game time) */
    uint16_t nw;
    uint8_t load;                         /* first take all the registers from regs */
    uint8_t pad[3];
    uint8_t regs[512];                    /* (part 0's 256, part 1's) */
    ym_write_t w[SND_MAX_WRITES];
} __attribute__((aligned(32))) snd_packet_t;   /* (a packet to itself in the ARM9's cache lines) */

typedef struct {
    volatile uint32_t head, tail;         /* packets made, packets rendered */
    volatile uint32_t busy;               /* bus clocks synthesising (wraps) */
    volatile uint32_t dropped;            /* packets the ARM9 had no room for */
    volatile uint32_t mute;               /* rewinding: silence (no packets come) */
    volatile uint32_t half_packets;       /* packets synthesised at half rate (the ARM7 behind) */
    volatile uint32_t halved;             /* (times it fell behind) */
    int16_t ring_l[SND_RING] __attribute__((aligned(32)));
    int16_t ring_r[SND_RING] __attribute__((aligned(32)));
    snd_packet_t pk[SND_PACKETS] __attribute__((aligned(32)));
} snd_shared_t;

#endif
