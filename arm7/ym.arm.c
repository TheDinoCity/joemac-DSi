/*
 * The YM2612 (FM), small enough for the ARM7: six channels of four
 * operators, made after the chip's documented workings -
 *
 *   phase: 20 bits, (fnum << block) >> 1 plus detune, times the multiple
 *   operators: the sine as log2 attenuation (sintab, from a quarter wave)
 *     and an exponent table, 14-bit output; the envelope's attenuation added
 *     in the log domain
 *   envelope: attack/decay/sustain/release on the chip's rate and increment
 *     tables, stepped every 3 of the chip's samples (in blocks of 16 output
 *     samples, with the envelopes held over a block), key scaling, TL, SL
 *   the 8 algorithms, operator 1's feedback, the LFO (AM and PM), channel
 *     3's own frequencies per operator, the DAC in place of channel 6
 *
 * - but not to the cycle: no SSG-EG, no 9-bit DAC ladder, modulation within
 * one sample. It runs at about half the chip's rate (YM_RATE, set by the
 * DS's sound hardware) and keeps its phases and envelopes in step with the
 * chip's own rate.
 */
#include <string.h>
#include <nds.h>
#include "ym.h"
#include "ym_tables.h"

#define CHIP_RATE 53267u               /* 7670453 / 144 (to the Hz) */
#define FAST ITCM_CODE ARM_CODE         /* (ITCM on an ARM9; on the ARM7 all its code is in its WRAM) */

/* ---- tables ---- */
DTCM_BSS static uint16_t sintab[1024];          /* -log2|sin| of the wave, 8.8, <<1 | negative */
DTCM_BSS static uint16_t exptab[256];           /* 2^-(i/256): 11 bits, <<2 */
static uint32_t step_q;                /* chip samples per output sample, 16.16 */
static uint32_t step_q1;               /* (at the full rate: ym_set_div) */

static const uint8_t dt_tab[4][32] = {
    { 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 5, 6, 6, 7 },
    { 1, 1, 1, 1, 2, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 5, 6, 6, 7, 8, 8, 9, 10, 11, 12, 13, 14, 16, 16, 16, 16 },
    { 2, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 5, 6, 6, 7, 8, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 20, 22, 22, 22, 22 },
};

/* envelope increments: 8 steps for each pattern */
static const uint8_t eg_inc[19][8] = {
    { 0, 1, 0, 1, 0, 1, 0, 1 }, { 0, 1, 0, 1, 1, 1, 0, 1 }, { 0, 1, 1, 1, 0, 1, 1, 1 }, { 0, 1, 1, 1, 1, 1, 1, 1 },
    { 1, 1, 1, 1, 1, 1, 1, 1 }, { 1, 1, 1, 2, 1, 1, 1, 2 }, { 1, 2, 1, 2, 1, 2, 1, 2 }, { 1, 2, 2, 2, 1, 2, 2, 2 },
    { 2, 2, 2, 2, 2, 2, 2, 2 }, { 2, 2, 2, 4, 2, 2, 2, 4 }, { 2, 4, 2, 4, 2, 4, 2, 4 }, { 2, 4, 4, 4, 2, 4, 4, 4 },
    { 4, 4, 4, 4, 4, 4, 4, 4 }, { 4, 4, 4, 8, 4, 4, 4, 8 }, { 4, 8, 4, 8, 4, 8, 4, 8 }, { 4, 8, 8, 8, 4, 8, 8, 8 },
    { 8, 8, 8, 8, 8, 8, 8, 8 }, { 16, 16, 16, 16, 16, 16, 16, 16 }, { 0, 0, 0, 0, 0, 0, 0, 0 },
};
static uint8_t eg_select[64], eg_shift[64];

/* LFO: chip samples per step (128 steps a cycle), AM depth shifts, PM depth (cents) */
static const uint8_t lfo_period[8] = { 108, 77, 71, 67, 62, 44, 8, 5 };
static const uint8_t ams_shift[4] = { 8, 3, 1, 0 };
/* the vibrato's depth per PMS: (2^(cents/1200) - 1) / 32 in 1/2^20s (cents 0 3.4 6.7 10 14 20 40 80) */
static const uint16_t pm_depth[8] = { 0, 64, 127, 189, 265, 379, 758, 1515 };

/* ---- state ---- */
enum { EG_ATTACK, EG_DECAY, EG_SUSTAIN, EG_RELEASE, EG_OFF };

typedef struct {
    uint32_t phase, inc;               /* phase: 20 bits << 12; inc per output sample */
    uint8_t dt, mul, tl, ks, ar, d1r, d2r, sl, rr, am;
    uint8_t state, key;
    uint16_t vol;                      /* the envelope's attenuation, 10 bits */
    uint16_t env;                      /* vol + TL (+ AM), for the output */
    uint8_t ksr;
    uint8_t rate, sh, sel;             /* the state's rate, and its step (kept: set_rate) */
    uint16_t mask;
} op_t;

typedef struct {
    op_t op[4];                        /* S1, S2, S3, S4 */
    uint16_t fnum; uint8_t block, kc;
    uint8_t fnum_hi;                   /* (the high byte waits for the low one) */
    uint8_t alg, fb, l, r, ams, pms;
    int32_t fb0, fb1;                  /* operator 1's last two outputs */
} ch_t;

static ch_t ch[6];
static struct { uint16_t fnum; uint8_t block, kc, fnum_hi; } ch3op[3];   /* special mode: S3, S1, S2 */
static uint8_t ch3_mode;
static uint8_t addr[2];
static uint16_t shadow[2][256];        /* the registers as written (0xFFFF: not yet) */
static uint8_t dac_on, dac;
static uint8_t lfo_on, lfo_rate, lfo_cnt;
static uint32_t lfo_acc;               /* chip samples, 16.16 */
static uint32_t eg_acc;                /* chip samples towards the next envelope step, 16.16 */
static uint16_t eg_cnt;

/* the register slot (0x30 + 4n) is S1, S3, S2, S4 */
static const uint8_t slot_op[4] = { 0, 2, 1, 3 };

void ym_init(uint32_t num, uint32_t den)
{
    for (int i = 0; i < 256; i++) {
        int v = logsin_q[i];
        for (int q = 0; q < 4; q++)            /* the quarters: up, down, and negative */
            sintab[q * 256 + ((q & 1) ? 255 - i : i)] = (uint16_t)(v << 1 | (q >> 1));
        exptab[i] = (uint16_t)(exp_q[i] << 2);
    }
    for (int r = 0; r < 64; r++) {
        int g = r >> 2, k = r & 3;
        if (g == 0) eg_select[r] = k < 2 ? 18 : 0;
        else if (g == 1) eg_select[r] = k < 2 ? 0 : 2;
        else if (g < 12) eg_select[r] = (uint8_t)k;
        else if (g < 15) eg_select[r] = (uint8_t)(4 + (g - 12) * 4 + k);
        else eg_select[r] = 16;
        eg_shift[r] = (uint8_t)(g < 12 ? 11 - g : 0);
    }
    /* chip samples an output sample, 16.16: CHIP_RATE / (num / den), rounded */
    uint64_t q = (uint64_t)CHIP_RATE * den * 65536u;
    step_q = step_q1 = (uint32_t)((q + num / 2) / num);
    ym_reset();
}

void ym_reset(void)
{
    memset(ch, 0, sizeof ch);
    memset(ch3op, 0, sizeof ch3op);
    for (int c = 0; c < 6; c++) {
        ch[c].l = ch[c].r = 1;
        for (int o = 0; o < 4; o++) { ch[c].op[o].state = EG_OFF; ch[c].op[o].vol = ch[c].op[o].env = 1023; }
    }
    ch3_mode = dac_on = 0; dac = 0x80;
    memset(shadow, 0xFF, sizeof shadow);
    lfo_on = lfo_rate = lfo_cnt = 0; lfo_acc = eg_acc = 0; eg_cnt = 1;
}

/* ---- frequencies ---- */
static uint8_t keycode(uint16_t fnum, uint8_t block)
{
    int f11 = (fnum >> 10) & 1, f10 = (fnum >> 9) & 1, f9 = (fnum >> 8) & 1, f8 = (fnum >> 7) & 1;
    int n3 = (f11 & (f10 | f9 | f8)) | ((!f11) & f10 & f9 & f8);
    return (uint8_t)(block << 2 | f11 << 1 | n3);
}

static int pm_offset(const ch_t *c, uint16_t fnum)   /* the LFO's vibrato, in fnum units */
{
    if (!lfo_on || !c->pms) return 0;
    int p = lfo_cnt;                               /* a triangle over the 128 steps, -32..32 */
    int tri = p < 32 ? p : p < 96 ? 64 - p : p - 128;
    int v = (int)fnum * tri * pm_depth[c->pms];   /* (no floats: the ARM7 has none) */
    return v < 0 ? -(-v >> 20) : v >> 20;
}

static void set_rate(op_t *o);

static void op_freq(ch_t *c, op_t *o, uint16_t fnum, uint8_t block, uint8_t kc)
{
    fnum = (uint16_t)((fnum + pm_offset(c, fnum)) & 0x7FF);
    int f = (fnum << block) >> 1;
    int d = dt_tab[o->dt & 3][kc];
    f = (o->dt & 4) ? f - d : f + d;
    f &= 0x1FFFF;
    uint32_t inc = o->mul ? (uint32_t)f * o->mul : (uint32_t)f >> 1;   /* chip phase units a chip sample */
    o->inc = (uint32_t)(((uint64_t)inc * step_q) >> 4);             /* (<< 12 for the fraction, / 65536) */
    o->ksr = (uint8_t)(kc >> (3 - o->ks));
    set_rate(o);
}

static void ch_freqs(int n)
{
    ch_t *c = &ch[n];
    if (n == 2 && ch3_mode) {
        static const uint8_t map[3] = { 2, 0, 1 };       /* the special frequencies are S3, S1, S2's */
        for (int i = 0; i < 3; i++)
            op_freq(c, &c->op[map[i]], ch3op[i].fnum, ch3op[i].block, ch3op[i].kc);
        op_freq(c, &c->op[3], c->fnum, c->block, c->kc);
    } else {
        for (int o = 0; o < 4; o++) op_freq(c, &c->op[o], c->fnum, c->block, c->kc);
    }
}

/* ---- the envelope ---- */
static inline int rate_of(const op_t *o, int r)   /* r: the 5-bit rate (or 2 * RR + 1) */
{
    if (!r) return 0;
    int x = 2 * r + o->ksr;
    return x > 63 ? 63 : x;
}

/* the rate of the op's state, kept (its registers, key scaling or state changed) */
static void set_rate(op_t *o)
{
    int r = 0;
    switch (o->state) {
    case EG_ATTACK: r = rate_of(o, o->ar); break;
    case EG_DECAY: r = rate_of(o, o->d1r); break;
    case EG_SUSTAIN: r = rate_of(o, o->d2r); break;
    case EG_RELEASE: r = rate_of(o, o->rr * 2 + 1); break;
    }
    if (o->vol >= 1023 && o->state != EG_ATTACK) {   /* (at the bottom: nothing to step) */
        if (o->state == EG_RELEASE) o->state = EG_OFF;
        r = 0;
    }
    o->rate = (uint8_t)r;
    o->sh = eg_shift[r];
    o->sel = eg_select[r];
    o->mask = (uint16_t)((1 << o->sh) - 1);
}

/* the op's output attenuation without the LFO's AM (kept whenever its parts change) */
static inline void env0(op_t *o)
{
    int e = o->vol + (o->tl << 3);
    o->env = (uint16_t)(e > 1023 ? 1023 : e);
}

static void update_env(op_t *o, const ch_t *c, int am)
{
    int e = o->vol + (o->tl << 3);
    if (o->am) e += am >> ams_shift[c->ams];
    o->env = (uint16_t)(e > 1023 ? 1023 : e);
}

static void key(op_t *o, int on)
{
    if (on && !o->key) {
        o->phase = 0;
        if (rate_of(o, o->ar) >= 62) { o->vol = 0; o->state = o->sl ? EG_DECAY : EG_SUSTAIN; }
        else o->state = EG_ATTACK;
    } else if (!on && o->key) {
        o->state = EG_RELEASE;
    }
    o->key = (uint8_t)on;
    set_rate(o);
    env0(o);
}

/* an op's envelope over the steps a..b of the counter (only the steps its rate takes) */
FAST static void eg_op(op_t *o, int a, int b)
{
    int t = (a + o->mask) & ~o->mask;
    if (t > b) return;
    while (o->rate && t <= b) {
        int inc = eg_inc[o->sel][(t >> o->sh) & 7];
        if (inc) {
            if (o->state == EG_ATTACK) {
                int v = o->vol + ((~(int)o->vol * inc) >> 4);
                if (v <= 0) { v = 0; o->state = EG_DECAY; set_rate(o); }
                o->vol = (uint16_t)v;
            } else {
                int v = o->vol + inc;
                if (o->state == EG_DECAY && v >= (o->sl == 15 ? 992 : o->sl << 5)) { o->state = EG_SUSTAIN; set_rate(o); }
                if (v >= 1023) { o->vol = 1023; set_rate(o); break; }   /* (rate 0 now) */
                o->vol = (uint16_t)v;
            }
        }
        t = (t + 1 + o->mask) & ~o->mask;
    }
    env0(o);
}

/* k steps of every envelope (one each 3 of the chip's samples; the counter runs 1..4095) */
FAST static void eg_steps(int k)
{
    int a = eg_cnt + 1, b = eg_cnt + k, b2 = 0;
    if (b > 4095) { b2 = b - 4095; b = 4095; }
    for (int n = 0; n < 6; n++)
        for (int j = 0; j < 4; j++) {
            op_t *o = &ch[n].op[j];
            if (!o->rate) continue;
            if (a <= b) eg_op(o, a, b);
            if (b2) eg_op(o, 1, b2);
        }
    eg_cnt = (uint16_t)(b2 ? b2 : b);
}

FAST static void lfo_step(void)
{
    lfo_cnt = (uint8_t)((lfo_cnt + 1) & 127);
    for (int n = 0; n < 6; n++) if (ch[n].pms) ch_freqs(n);
}

/* ---- registers ---- */
void ym_write(int port, uint8_t v)
{
    int part = port >> 1;
    if (!(port & 1)) { addr[part] = v; return; }
    int r = addr[part];
    /* (the same value again changes nothing - but for the keys, and the
     * frequencies' second bytes, which take the first's) */
    if (r != 0x28 && (r & 0xF0) != 0xA0) {
        if (shadow[part][r] == v) return;
        shadow[part][r] = v;
    }
    if (part == 0 && r < 0x30) {
        switch (r) {
        case 0x22:
            lfo_on = (v >> 3) & 1; lfo_rate = v & 7;
            if (!lfo_on) {
                lfo_cnt = 0;
                for (int n = 0; n < 6; n++) {
                    if (ch[n].pms) ch_freqs(n);
                    for (int k = 0; k < 4; k++) env0(&ch[n].op[k]);
                }
            }
            break;
        case 0x27: {
            uint8_t m = (v >> 6) != 0;
            if (m != ch3_mode) { ch3_mode = m; ch_freqs(2); }
            break;
        }
        case 0x28: {
            int c = v & 3;
            if (c == 3) break;
            c += (v & 4) ? 3 : 0;
            for (int k = 0; k < 4; k++) key(&ch[c].op[k], (v >> (4 + k)) & 1);
            break;
        }
        case 0x2A: dac = v; break;
        case 0x2B: dac_on = v >> 7; break;
        }
        return;
    }
    int cn = r & 3;
    if (cn == 3) return;
    ch_t *c = &ch[part * 3 + cn];
    if (r >= 0x30 && r < 0xA0) {
        op_t *o = &c->op[slot_op[(r >> 2) & 3]];
        switch (r & 0xF0) {
        case 0x30: o->dt = (v >> 4) & 7; o->mul = v & 15; ch_freqs(part * 3 + cn); break;
        case 0x40: o->tl = v & 0x7F; env0(o); break;
        case 0x50: o->ks = v >> 6; o->ar = v & 31; ch_freqs(part * 3 + cn); break;
        case 0x60: o->am = v >> 7; o->d1r = v & 31; env0(o); break;
        case 0x70: o->d2r = v & 31; break;
        case 0x80: o->sl = v >> 4; o->rr = v & 15; break;
        default: return;
        }
        set_rate(o);
        return;
    }
    switch (r & 0xFC) {
    case 0xA0:
        c->fnum = (uint16_t)((c->fnum_hi & 7) << 8 | v);
        c->block = (c->fnum_hi >> 3) & 7;
        c->kc = keycode(c->fnum, c->block);
        ch_freqs(part * 3 + cn);
        break;
    case 0xA4: c->fnum_hi = v & 0x3F; break;
    case 0xA8:
        if (part == 0) {
            ch3op[cn].fnum = (uint16_t)((ch3op[cn].fnum_hi & 7) << 8 | v);
            ch3op[cn].block = (ch3op[cn].fnum_hi >> 3) & 7;
            ch3op[cn].kc = keycode(ch3op[cn].fnum, ch3op[cn].block);
            ch_freqs(2);
        }
        break;
    case 0xAC: if (part == 0) ch3op[cn].fnum_hi = v & 0x3F; break;
    case 0xB0: c->fb = (v >> 3) & 7; c->alg = v & 7; break;
    case 0xB4: {
        uint8_t pms = v & 7;
        c->l = v >> 7; c->r = (v >> 6) & 1; c->ams = (v >> 4) & 3;
        for (int k = 0; k < 4; k++) env0(&c->op[k]);
        if (pms != c->pms) { c->pms = pms; ch_freqs(part * 3 + cn); }
        break;
    }
    }
}

/* All the registers again (after a state load): keys off, the rest as set. */
void ym_load(const uint8_t *part0, const uint8_t *part1)
{
    ym_reset();
    for (int p = 0; p < 2; p++) {
        const uint8_t *reg = p ? part1 : part0;
        for (int r = 0x30; r < 0xB8; r++) {
            if (r >= 0xA0 && r < 0xB0) continue;
            ym_write(p * 2, (uint8_t)r); ym_write(p * 2 + 1, reg[r]);
        }
        for (int r = 0xA4; r >= 0xA0; r -= 4)         /* (the high byte first) */
            for (int k = 0; k < 3; k++) { ym_write(p * 2, (uint8_t)(r + k)); ym_write(p * 2 + 1, reg[r + k]); }
        if (!p) for (int r = 0xAC; r >= 0xA8; r -= 4)
            for (int k = 0; k < 3; k++) { ym_write(0, (uint8_t)(r + k)); ym_write(1, reg[r + k]); }
    }
    static const uint8_t global[] = { 0x22, 0x27, 0x2A, 0x2B };
    for (unsigned i = 0; i < sizeof global; i++) { ym_write(0, global[i]); ym_write(1, part0[global[i]]); }
}

/* ---- the sound ---- */
static inline int32_t op_out(uint32_t phase, int env4, int32_t mod)
{
    int w = sintab[((phase >> 22) + (uint32_t)mod) & 1023];
    int t = (w >> 1) + env4;
    if (t >= 13 << 8) return 0;
    int32_t v = exptab[t & 0xFF] >> (t >> 8);
    return (w & 1) ? -v : v;
}

/* the carriers of each algorithm (S1..S4 as bits 0..3) */
static const uint8_t carriers[8] = { 8, 8, 8, 8, 10, 14, 14, 15 };

#define BLOCK 16                       /* samples with the envelopes held (0.6 ms) */

/* a channel's n samples, added to acc */
FAST static void ch_block(ch_t *c, int32_t *acc, int n)
{
    op_t *o = c->op;
    uint32_t p1 = o[0].phase, p2 = o[1].phase, p3 = o[2].phase, p4 = o[3].phase;
    const uint32_t i1 = o[0].inc, i2 = o[1].inc, i3 = o[2].inc, i4 = o[3].inc;
    const int e1 = o[0].env << 2, e2 = o[1].env << 2, e3 = o[2].env << 2, e4 = o[3].env << 2;
    int32_t f0 = c->fb0, f1 = c->fb1;
    const int fbs = c->fb ? 10 - c->fb : 0, alg = c->alg;
    /* (a loop each algorithm: o1 is S1, with its feedback; out the channel's) */
#define LOOP(body) \
    for (int s = 0; s < n; s++) { \
        int32_t o1 = op_out(p1, e1, fbs ? (f0 + f1) >> fbs : 0), o2, o3, out; \
        f1 = f0; f0 = o1; \
        body; \
        (void)o2; (void)o3; \
        p1 += i1; p2 += i2; p3 += i3; p4 += i4; \
        acc[s] += out > 8191 ? 8191 : out < -8192 ? -8192 : out; \
    }
    switch (alg) {
    case 0: LOOP(o2 = op_out(p2, e2, o1 >> 1); o3 = op_out(p3, e3, o2 >> 1); out = op_out(p4, e4, o3 >> 1)) break;
    case 1: LOOP(o2 = op_out(p2, e2, 0); o3 = op_out(p3, e3, (o1 + o2) >> 1); out = op_out(p4, e4, o3 >> 1)) break;
    case 2: LOOP(o2 = op_out(p2, e2, 0); o3 = op_out(p3, e3, o2 >> 1); out = op_out(p4, e4, (o1 + o3) >> 1)) break;
    case 3: LOOP(o2 = op_out(p2, e2, o1 >> 1); o3 = op_out(p3, e3, 0); out = op_out(p4, e4, (o2 + o3) >> 1)) break;
    case 4: LOOP(o2 = op_out(p2, e2, o1 >> 1); o3 = op_out(p3, e3, 0); out = o2 + op_out(p4, e4, o3 >> 1)) break;
    case 5: LOOP(out = op_out(p2, e2, o1 >> 1) + op_out(p3, e3, o1 >> 1) + op_out(p4, e4, o1 >> 1)) break;
    case 6: LOOP(out = op_out(p2, e2, o1 >> 1) + op_out(p3, e3, 0) + op_out(p4, e4, 0)) break;
    default: LOOP(out = o1 + op_out(p2, e2, 0) + op_out(p3, e3, 0) + op_out(p4, e4, 0)) break;
    }
#undef LOOP
    o[0].phase = p1; o[1].phase = p2; o[2].phase = p3; o[3].phase = p4;
    c->fb0 = f0; c->fb1 = f1;
}

/* n samples; dac: the DAC's value at each (NULL: the register's) */
FAST static void render(int16_t *left, int16_t *right, int n, const uint8_t *dacs)
{
    DTCM_BSS static int32_t acc_l[BLOCK], acc_r[BLOCK], one[BLOCK];
    while (n > 0) {
        int m = n < BLOCK ? n : BLOCK;
        /* the envelope steps (every 3 of the chip's samples) and the LFO's in these samples */
        eg_acc += step_q * (uint32_t)m;
        int k = 0;
        while (eg_acc >= 3u << 16) { eg_acc -= 3u << 16; k++; }
        if (k) eg_steps(k);
        int am = 0;
        if (lfo_on) {
            lfo_acc += step_q * (uint32_t)m;
            uint32_t per = (uint32_t)lfo_period[lfo_rate] << 16;
            while (lfo_acc >= per) { lfo_acc -= per; lfo_step(); }
            am = (lfo_cnt < 64 ? lfo_cnt : 127 - lfo_cnt) * 2;
        }
        memset(acc_l, 0, sizeof acc_l);
        memset(acc_r, 0, sizeof acc_r);
        for (int k6 = 0; k6 < 6; k6++) {
            ch_t *c = &ch[k6];
            if (!c->l && !c->r) continue;
            if (k6 == 5 && dac_on) {
                for (int s = 0; s < m; s++) {
                    int32_t d = ((int32_t)(dacs ? dacs[s] : dac) - 128) << 6;
                    if (c->l) acc_l[s] += d;
                    if (c->r) acc_r[s] += d;
                }
                continue;
            }
            if (lfo_on && c->ams)
                for (int k = 0; k < 4; k++) if (c->op[k].am) update_env(&c->op[k], c, am);
            /* (silent if every carrier is) */
            uint8_t cm = carriers[c->alg];
            int live = 0;
            for (int k = 0; k < 4; k++) if ((cm >> k) & 1 && c->op[k].env < 832) live = 1;
            if (!live) {
                for (int k = 0; k < 4; k++) c->op[k].phase += c->op[k].inc * (uint32_t)m;
                continue;
            }
            if (c->l && c->r) {
                memset(one, 0, sizeof one);
                ch_block(c, one, m);
                for (int s = 0; s < m; s++) { acc_l[s] += one[s]; acc_r[s] += one[s]; }
            } else ch_block(c, c->l ? acc_l : acc_r, m);
        }
        /* six channels at most 8191 each: about 3/4 of them fits */
        for (int s = 0; s < m; s++) {
            int32_t l = (acc_l[s] * 3) >> 2, r = (acc_r[s] * 3) >> 2;
            left[s] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
            right[s] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
        }
        left += m; right += m; n -= m;
        if (dacs) dacs += m;
    }
}

/* the output at 1/div of the rate ym_init set (1 or 2: when the CPU can't keep up) */
void ym_set_div(int div)
{
    step_q = step_q1 * (uint32_t)div;
    for (int n = 0; n < 6; n++) ch_freqs(n);
}

void ym_render(int16_t *left, int16_t *right, int n)
{
    render(left, right, n, NULL);
}

/*
 * A frame's samples with its writes (their positions times scale, 16.16:
 * a frame stretched or squeezed a little). The writes take effect at the start of
 * the BLOCK they fall in (up to 0.6 ms early: the envelopes and the mixing
 * are a block at a time), except the DAC's, which keep their samples.
 */
void ym_run(const ym_write_t *w, int nw, int16_t *left, int16_t *right, int samples, uint32_t scale)
{
    static uint8_t dacs[YM_MAX_SAMPLES];
    if (samples > YM_MAX_SAMPLES) samples = YM_MAX_SAMPLES;
    int done = 0, dpos = 0;
    for (int i = 0; i <= nw; i++) {
        int at = i < nw ? (int)((w[i].at * scale) >> 16) : samples;
        if (at > samples) at = samples;
        int dac_write = i < nw && w[i].port == 1 && addr[0] == 0x2A;
        /* the DAC's value up to here */
        if (at > dpos) { memset(dacs + dpos, dac, (size_t)(at - dpos)); dpos = at; }
        /* the blocks before this write's (all of them, at the end) */
        int upto = i < nw ? at - at % BLOCK : samples;
        if (dac_write) upto = done;        /* (a DAC write needn't end a block) */
        if (upto > done) { render(left + done, right + done, upto - done, dacs + done); done = upto; }
        if (i < nw) ym_write(w[i].port, w[i].v);
    }
}
