/*
 * The ARM7: libnds's usual ARM7 work (input, touch, the sound FIFO for the
 * PSG's channels, the system FIFO for the SD card and sleep, the clock), and
 * the YM2612.
 *
 * The YM2612 (ym.c) plays as a stereo stream: two sound channels (0 left, 1
 * right) loop the shared ring at SND_RATE, and timer 0 (a sample's bus
 * clocks) cascading into timer 1 counts the samples played. Each VBlank the
 * ARM7 renders the ARM9's packets (common/sound_ipc.h) until it is AHEAD of
 * the playing, a packet's samples stretched by up to 3% to stay there. With
 * no packet and the playing close behind (the game running slow), it goes
 * on without one: notes hold rather than the sound breaking up. If it can't
 * keep up itself, it drops to half the rate for a while (synth below).
 */
#include <string.h>
#include <nds.h>
#include "sound_ipc.h"

#define AHEAD 1200                     /* samples to keep rendered ahead (45 ms) */
#define LOW 400                        /* below this with no packet: go on without one */
#define WRAP ((int32_t)65536 * SND_TIMER_TICKS)   /* (the clock below wraps here) */

static snd_shared_t *sh;
static volatile int started;
static uint32_t written, played;
static uint16_t timer_was;
static int16_t buf_l[YM_MAX_SAMPLES], buf_r[YM_MAX_SAMPLES];

volatile bool exit_loop = false;

static void power_button_callback(void)
{
    exit_loop = true;
}

/*
 * Where the ARM7 has got to, for the ARM9's boot screen: in the 4 bits of
 * REG_IPC_SYNC it can set for the ARM9 (bits 0-2 the stage, bit 3 flipped
 * each VBlank). 1 main, 2 FIFO up, 3 all set up, 4/5 the main loop going
 * round, 6 the FIFO thread ran (a ping), 7 main returned.
 */
static volatile int stage, vbit;

static void show(void)
{
    REG_IPC_SYNC = (uint16_t)((REG_IPC_SYNC & ~0x0F00) | ((stage | vbit) << 8));
}

static void set_stage(int s)
{
    int old = enterCriticalSection();
    stage = s;
    show();
    leaveCriticalSection(old);
}

static void vblank_handler(void)
{
    vbit ^= 8;
    show();
    inputGetAndSend();
}

static void address_handler(void *address, void *userdata)
{
    (void)userdata;
    sh = address;
}

static void value_handler(u32 value, void *userdata)
{
    (void)userdata;
    if (value == SND_PING) {
        set_stage(6);
        fifoSendValue32(FIFO_SOUND_IPC, SND_PONG);
    }
}

/* bus clocks, from the sample counter (wraps at WRAP) */
static int32_t clock_now(void)
{
    uint16_t a, b, lo;
    do { a = TIMER1_DATA; lo = TIMER0_DATA; b = TIMER1_DATA; } while (a != b);
    return (int32_t)a * SND_TIMER_TICKS + (int32_t)(uint16_t)(lo - (65536 - SND_TIMER_TICKS));
}

static void start_stream(void)
{
    ym_init(SND_CLOCK, SND_TIMER_TICKS);
    int old = enterCriticalSection();
    for (int c = 0; c < 2; c++) {
        SCHANNEL_CR(c) = 0;
        SCHANNEL_SOURCE(c) = (uint32_t)(c ? sh->ring_r : sh->ring_l);
        SCHANNEL_TIMER(c) = (uint16_t)(65536 - SND_TIMER_TICKS / 2);
        SCHANNEL_REPEAT_POINT(c) = 0;
        SCHANNEL_LENGTH(c) = SND_RING * 2 / 4;
    }
    TIMER0_CR = 0; TIMER1_CR = 0;
    TIMER0_DATA = (uint16_t)(65536 - SND_TIMER_TICKS);
    TIMER1_DATA = 0;
    for (int c = 0; c < 2; c++)
        SCHANNEL_CR(c) = SCHANNEL_ENABLE | SOUND_REPEAT | SOUND_FORMAT_16BIT |
                         SOUNDXCNT_VOL_MUL(127) | SOUND_PAN(c ? 127 : 0);
    TIMER1_CR = TIMER_ENABLE | TIMER_CASCADE;
    TIMER0_CR = TIMER_ENABLE | TIMER_DIV_1;
    leaveCriticalSection(old);
    timer_was = 0; played = 0;
    written = AHEAD;                   /* (the ring starts silent) */
    started = 1;
}

static void put(const int16_t *l, const int16_t *r, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t k = (written + i) & (SND_RING - 1);
        sh->ring_l[k] = l[i];
        sh->ring_r[k] = r[i];
    }
    written += n;
}

static int fill_now(void)
{
    uint16_t t = TIMER1_DATA;
    played += (uint16_t)(t - timer_was);
    timer_was = t;
    return (int)(written - played);
}

/*
 * Half rate: when the ARM7 can't keep up (the playing catching up with it
 * while packets wait), it synthesises at half the rate and doubles the
 * samples back up (linear), for at least a second (HALF_HOLD packets) at a
 * time.
 */
#define HALF_HOLD 60
static int half, half_left;
static int16_t half_l[YM_MAX_SAMPLES / 2 + 1], half_r[YM_MAX_SAMPLES / 2 + 1];
static int16_t last_l, last_r;

static void set_half(int on)
{
    if (on == half) return;
    half = on;
    ym_set_div(on ? 2 : 1);
}

/* n samples (n even when half) into buf_l/buf_r */
static void synth(const snd_packet_t *p, int n, int from)
{
    if (!half) {
        if (p) ym_run(p->w, p->nw, buf_l, buf_r, n, ((uint32_t)n << 16) / (uint32_t)from);
        else ym_render(buf_l, buf_r, n);
    } else {
        int h = n / 2;
        if (p) ym_run(p->w, p->nw, half_l, half_r, h, ((uint32_t)h << 16) / (uint32_t)from);
        else ym_render(half_l, half_r, h);
        for (int i = 0; i < h; i++) {
            buf_l[2 * i] = (int16_t)((last_l + half_l[i]) >> 1);
            buf_r[2 * i] = (int16_t)((last_r + half_r[i]) >> 1);
            buf_l[2 * i + 1] = last_l = half_l[i];
            buf_r[2 * i + 1] = last_r = half_r[i];
        }
    }
    if (!half && n) { last_l = buf_l[n - 1]; last_r = buf_r[n - 1]; }
}

/* the time since *t, added to busy (as it goes: a service can run long) */
static void count_busy(int32_t *t)
{
    int32_t now = clock_now(), d = now - *t;
    if (d < 0) d += WRAP;
    sh->busy += (uint32_t)d;
    *t = now;
}

/* render up to AHEAD of the playing */
static void service(void)
{
    int32_t t0 = clock_now();
    int fill = fill_now();
    if (fill < 0 || fill > SND_RING - 1100) {   /* (behind, or far ahead: start again) */
        written = played + 64;
        fill = 64;
    }
    if (sh->mute) {                     /* (rewinding: what's left dropped, up to the registers' packet) */
        while (sh->tail != sh->head && !sh->pk[sh->tail % SND_PACKETS].load) sh->tail++;
        if (fill < AHEAD) {
            memset(buf_l, 0, sizeof buf_l);
            memset(buf_r, 0, sizeof buf_r);
            put(buf_l, buf_r, AHEAD - fill);
            last_l = last_r = 0;
        }
        return;
    }
    while (fill < AHEAD) {
        uint32_t head = sh->head, tail = sh->tail;
        int q = (int)(head - tail);
        if (q > 0) {
            const snd_packet_t *p = &sh->pk[tail % SND_PACKETS];
            int n = p->samples;
            /* behind (packets waiting, the playing close): half rate for a while */
            if (q >= 3 && fill < AHEAD / 2) { set_half(1); half_left = HALF_HOLD; sh->halved++; }
            else if (half && --half_left <= 0) set_half(0);
            /* the latency, with the packets still to come, against AHEAD */
            int late = fill + (q - 1) * n, lim = n / 32 + 1;
            int adjust = (AHEAD - late) / 8;
            if (adjust < -lim) adjust = q > 4 ? -n / 4 : -lim;   /* (a pile: catch up faster) */
            if (adjust > lim) adjust = lim;
            int out = n + adjust;
            if (out > YM_MAX_SAMPLES) out = YM_MAX_SAMPLES;
            if (out < 2) out = 2;
            out &= ~1;
            if (p->load) ym_load(p->regs, p->regs + 256);
            synth(p, out, n ? n : 1);
            put(buf_l, buf_r, out);
            sh->tail = tail + 1;
            if (half) sh->half_packets++;
        } else if (fill < LOW) {
            synth(NULL, 64, 64);
            put(buf_l, buf_r, 64);
        } else {
            break;
        }
        count_busy(&t0);
        fill = fill_now();
    }
    count_busy(&t0);
}

int main(void)
{
    set_stage(1);
    enableSound();
    readUserSettings();
    ledBlink(0);
    touchInit();

    irqInit();
    fifoInit();
    set_stage(2);
    installSoundFIFO();                 /* (the ARM9 plays the PSG on the DS's PSG channels) */
    installSystemFIFO();                /* sleep mode, storage, firmware */
    setPowerButtonCB(power_button_callback);
    initClockIRQTimer(LIBNDS_DEFAULT_TIMER_RTC);
    irqSet(IRQ_VBLANK, vblank_handler);
    irqEnable(IRQ_VBLANK);

    fifoSetAddressHandler(FIFO_SOUND_IPC, address_handler, 0);
    fifoSetValue32Handler(FIFO_SOUND_IPC, value_handler, 0);
    fifoSendValue32(FIFO_SOUND_IPC, SND_ARM7_HELLO);   /* (up: the ARM9 shows it) */
    set_stage(3);

    while (!exit_loop) {
        const uint16_t key_mask = KEY_SELECT | KEY_START | KEY_L | KEY_R;
        if ((~REG_KEYINPUT & key_mask) == key_mask) exit_loop = true;
        if (sh && !started) start_stream();
        if (started) service();
        if (stage == 3 || stage == 4 || stage == 5) set_stage(stage == 4 ? 5 : 4);
#ifdef ARM7_THREADS
        cothread_yield_irq(IRQ_VBLANK);  /* (newer libnds: the FIFO thread runs meanwhile) */
#else
        swiWaitForVBlank();              /* (older: no ARM7 threads; FIFO in the interrupt) */
#endif
    }
    set_stage(7);
    return 0;
}
