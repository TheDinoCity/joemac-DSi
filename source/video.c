/*
 * The top screen: the game's frame drawn by the DS's main 2D engine.
 *
 * The game hands over each frame decoded (vdp_frame_t: the VDP's planes,
 * scroll, window, sprites and palette). The DS has the same kinds of things -
 * tiled backgrounds, sprites, 16-colour palettes - so the frame is translated,
 * not drawn pixel by pixel. Two views (Select):
 *
 * Scaled (the start): all 320x224, shrunk to 256x192 by the affine hardware
 * (4 of every 5 columns, 6 of every 7 lines):
 *
 *   BG2  plane A, low-priority cells       affine, 8-bit tiles, extended palettes
 *   BG3  plane B, low-priority cells       affine
 *   OBJ  in this order, front first: high sprites, plane A's high cells,
 *        plane B's high cells, low sprites - shrunk in software onto the
 *        backgrounds' grid, as plain sprites (so pieces of a big sprite meet)
 *
 * High cells are few (under 10% of either plane, mostly under 5%), so they
 * go as sprites, in runs of up to 4 cells.
 *
 * 1:1 (following the player, or a fixed part): a 256x192 window of it,
 *
 *   BG0  plane A, high-priority cells      (priority 0)
 *   BG1  plane B, high-priority cells      (priority 1)
 *   BG2  plane A, low-priority cells       (priority 2)
 *   BG3  plane B, low-priority cells       (priority 3)
 *   OBJ  sprites: high priority 0, low priority 2
 *
 * Both keep the Mega Drive's order (high sprites, high A, high B, low
 * sprites, low A, low B, backdrop). A cell's priority picks which of its
 * plane's two maps it goes in; the other gets an empty cell.
 *
 * Tiles: the Mega Drive has 2048 tile numbers, a DS background 1024, so each
 * plane has a cache of 1024 DS tiles (slot 0 is kept empty), filled with the
 * tiles its name table uses; a tile is re-sent when the game rewrites it
 * (vdp_tile_dirty). A plane uses at most ~550 different tiles at once. The
 * maps follow the name tables: a cell is redone when the game writes its
 * entry.
 *
 * Scroll: per line, by HBlank DMA (1:1: into BGxHOFS/VOFS; scaled: into
 * the affine backgrounds' reference points). Column vscroll (one boss) uses
 * the column under the middle of the view. The window (title, menus,
 * cutscenes) is written into plane A's cells.
 *
 * Everything is built into buffers in main RAM while the game runs, and
 * copied to the hardware at the DS's VBlank (an interrupt), so the game is
 * never held up by the display unless it is ahead of it.
 *
 * VRAM: banks A and B the backgrounds (0x06000000, 256 KB), E the sprites,
 * F the extended palettes (BG2, BG3).
 */
#include <stdio.h>
#include <string.h>
#include "dsi.h"

#define VIEW_W 256
#define VIEW_H 192

/* the scaled view: source pixels per screen pixel, 8.8 */
#define SCALE_X ((320 << 8) / VIEW_W)
#define SCALE_Y ((224 << 8) / VIEW_H)  /* (within a line; each line's own is set: 7/6) */

/* 1:1: BG n's map at screen base n*4 (8 KB each: room for 64x64); plane A's
 * tiles at char base 2 (32 KB), plane B's at char base 4 */
#define MAP_BASE(n) ((n) * 4)
#define CHAR_A 2
#define CHAR_B 4
/* scaled: the maps (64x64, 8 KB) at screen bases 0 and 4, the 8-bit tiles
 * (64 KB) at char bases 1 and 5 */
#define S_MAP(p) ((p) * 4)
#define S_CHAR(p) (1 + (p) * 4)

/* ---- Mega Drive tiles in DS order ---- */
static uint32_t tiles[2048][8];        /* a word per row, the left pixel in the low nibble */
static uint16_t tile_ver[2048];        /* counts the game's rewrites of each tile */

static void convert(int t)
{
    const uint8_t *s = &vdp_vram[t * 32];
    for (int i = 0; i < 8; i++, s += 4) {
        uint32_t w = s[0] | s[1] << 8 | s[2] << 16 | (uint32_t)s[3] << 24;
        tiles[t][i] = ((w >> 4) & 0x0F0F0F0F) | ((w & 0x0F0F0F0F) << 4);
    }
    tile_ver[t]++;
}

/* a row the other way round (a horizontal flip) */
static inline uint32_t flip_row(uint32_t w)
{
    w = (w >> 16) | (w << 16);
    w = ((w & 0x00FF00FF) << 8) | ((w >> 8) & 0x00FF00FF);
    return ((w & 0x0F0F0F0F) << 4) | ((w >> 4) & 0x0F0F0F0F);
}

/* ---- the plane tile caches ----
 * Each of a plane's cells holds a slot; a slot is free to reuse when no cell
 * holds it (it keeps its tile meanwhile, in case that comes back). */
typedef struct {
    uint16_t slot_of[2048];            /* MD tile -> DS slot (0: none) */
    uint16_t gen_of[1024];             /* DS slot -> MD tile (0xFFFF: none) */
    uint16_t refs[1024];               /* cells that hold it */
    int next;                          /* where the search for a free slot goes on */
    uint16_t queue[1024];              /* slots to send */
    int nq;
    uint8_t queued[1024];
    int full;                          /* (debug) a plane wanted more than 1023 tiles */
} tcache_t;
static tcache_t cache[2];

static void cache_reset(tcache_t *c)
{
    memset(c->slot_of, 0, sizeof c->slot_of);
    memset(c->gen_of, 0xFF, sizeof c->gen_of);
    memset(c->refs, 0, sizeof c->refs);
    c->next = 1; c->nq = 0;
    memset(c->queued, 0, sizeof c->queued);
}

static void enqueue(tcache_t *c, int s)
{
    if (!c->queued[s]) { c->queued[s] = 1; c->queue[c->nq++] = (uint16_t)s; }
}

static int slot_for(tcache_t *c, int t)
{
    int s = c->slot_of[t];
    if (s) return s;
    for (int n = 0; n < 1023; n++) {
        s = c->next;
        if (++c->next == 1024) c->next = 1;
        if (c->refs[s]) continue;
        if (c->gen_of[s] != 0xFFFF) c->slot_of[c->gen_of[s]] = 0;
        c->gen_of[s] = (uint16_t)t;
        c->slot_of[t] = (uint16_t)s;
        enqueue(c, s);
        return s;
    }
    c->full = 1;
    return 0;
}

/* ---- what goes to the hardware at VBlank ---- */
static uint16_t maps[4][64 * 64];      /* 0/1: planes A/B high, 2/3: low (1:1's layout) */
static uint16_t bgsize;                /* 1:1: BG_32x32 etc. (both planes are the same size) */
static int map_words;                  /* 1:1: of each map to send */
static int plane_cw, plane_ch;         /* the planes' size in cells (at most 64) */
static uint16_t pal[256];              /* BG and OBJ: 4 palettes of 16 */
static uint16_t oam[128 * 4];
#define OBJ_UNITS 384                  /* 128-byte units of sprite tiles (48 KB) */
static uint32_t obj_tiles[OBJ_UNITS * 32];
static int obj_units;
static int display_on;
/* per line: 1:1 the 4 BGs' HOFS|VOFS<<16; scaled BG2's and BG3's X and Y (20.8) */
static uint32_t hdma_build[(VIEW_H + 1) * 4], hdma_live[(VIEW_H + 1) * 4];
static volatile int pending;           /* a frame is built and waits for VBlank */
int frames_shown;
volatile int vblank_count;
static uint16_t game_pal[64];          /* the game's colours as they are */
const uint16_t *video_game_palette(void) { return game_pal; }

/* ---- the view ---- */
enum { VIEW_SCALED, VIEW_FOLLOW, VIEW_TOP, VIEW_MIDDLE, VIEW_BOTTOM, VIEW_MODES };   /* (the first: the start) */
static int view_x = 32, view_y = 16;
static int view_mode;
static int layout = -1;                /* the frame built: 0 1:1, 1 scaled */
static int shown_layout = -1;          /* what the hardware is set up for */
static int fresh;                      /* the layout changed: VRAM's tiles and maps start again */
int video_view_x(void) { return view_mode == VIEW_SCALED ? 0 : view_x; }
int video_view_y(void) { return view_mode == VIEW_SCALED ? 0 : view_y; }
int video_view_w(void) { return view_mode == VIEW_SCALED ? VDP_W : VIEW_W; }
int video_view_h(void) { return view_mode == VIEW_SCALED ? 224 : VIEW_H; }
void video_cycle_view(void) { view_mode = (view_mode + 1) % VIEW_MODES; }

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void update_view(const vdp_frame_t *f)
{
    int maxx = f->width - VIEW_W, maxy = f->height - VIEW_H;
    if (maxx < 0) maxx = 0;
    if (maxy < 0) maxy = 0;
    game_info_t gi;
    game_info(&gi);
    const game_player_t *p = gi.player[0].present ? &gi.player[0] : &gi.player[1];
    int follow = gi.playing && p->present && p->x;
    if (view_mode == VIEW_FOLLOW && follow) {
        /* keep the player in the middle half of the view */
        int px = p->x - gi.camera_x, py = p->y - gi.camera_y;
        if (px < view_x + 80) view_x = px - 80;
        if (px > view_x + VIEW_W - 80) view_x = px - (VIEW_W - 80);
        if (py < view_y + 64) view_y = py - 64;
        if (py > view_y + VIEW_H - 64) view_y = py - (VIEW_H - 64);
    } else {
        view_x = maxx / 2;
        view_y = view_mode == VIEW_TOP ? 0 : view_mode == VIEW_BOTTOM ? maxy : maxy / 2;
    }
    view_x = clamp(view_x, 0, maxx);
    view_y = clamp(view_y, 0, maxy);
}

/* ---- the planes' cells ----
 * Kept in step with the name tables: a cell is redone when the game writes
 * its name table entry (vdp_tile_dirty covers all of VRAM, name tables too),
 * or all of a plane's when it moves or changes size. */
static inline int map_index(int cx, int cy, int w)
{
    return ((cy >> 5) * (w >> 5) + (cx >> 5)) * 1024 + (cy & 31) * 32 + (cx & 31);
}

static uint16_t cell_slot[2][64 * 64]; /* by map index */
static int high_count[2];              /* a plane's high cells */
static struct { uint16_t base; uint8_t w, h; } plane_was[2];
static int maps_changed;

static inline uint16_t nt_word(const uint8_t *vram, uint32_t a)
{
    a &= 0xFFFF;
    return (uint16_t)(vram[a] << 8 | vram[a + 1]);
}

/* cell i of plane p's maps (high and low) shows the name table word md */
static void set_cell(int p, int i, uint16_t md)
{
    tcache_t *c = &cache[p];
    int s = slot_for(c, md & 0x7FF);
    if (s) c->refs[s]++;
    int old = cell_slot[p][i];
    if (old) c->refs[old]--;
    cell_slot[p][i] = (uint16_t)s;
    uint16_t e = (uint16_t)(s | ((md >> 11) & 1) << 10 | ((md >> 12) & 1) << 11 | ((md >> 13) & 3) << 12);
    high_count[p] += ((md & 0x8000) ? 1 : 0) - (maps[p][i] ? 1 : 0);
    if (md & 0x8000) { maps[p][i] = e; maps[p + 2][i] = 0; }
    else { maps[p + 2][i] = e; maps[p][i] = 0; }
    maps_changed = 1;
}

static int plane_w(const vdp_frame_t *f, int p) { return f->plane[p].w > 64 ? 64 : f->plane[p].w; }
static int plane_h(const vdp_frame_t *f, int p) { return f->plane[p].h > 64 ? 64 : f->plane[p].h; }

/* ---- the window ----
 * It shows instead of plane A where it is on, so its cells are written into
 * plane A's, where the screen shows them (exact when the scroll is a whole
 * number of cells, which it is where the game uses the window). `covered`
 * marks those cells: plane A's own entries don't go there. They are redone
 * when the window moves (its lines, or plane A's scroll on them, change) or
 * when the game writes the window's entries. */
static uint8_t covered[64 * 64];
static struct { int16_t from[30], to[30], hs[30], vs; uint16_t base; uint8_t w, on; } win_now, win_was;

static void window_place(const vdp_frame_t *f)
{
    memset(&win_now, 0, sizeof win_now);
    for (int r = 0; r < 30 && r * 8 < f->height; r++) {
        int l = r * 8;
        if (f->win_to[l] <= f->win_from[l]) continue;
        win_now.from[r] = f->win_from[l]; win_now.to[r] = f->win_to[l];
        win_now.hs[r] = f->hscroll[0][l];
        win_now.on = 1;
    }
    if (win_now.on) { win_now.vs = f->vscroll[0][0]; win_now.base = f->window.base; win_now.w = f->window.w; }
}

/* plane A's map index that the window's cell (cx, r) goes to, or -1 */
static int window_target(const vdp_frame_t *f, int cx, int r)
{
    if (r >= 30 || win_now.to[r] <= win_now.from[r]) return -1;
    if (cx < win_now.from[r] >> 3 || cx >= (win_now.to[r] + 7) >> 3) return -1;
    int w = plane_w(f, 0), h = plane_h(f, 0);
    int pcy = ((r * 8 + win_now.vs) >> 3) & (h - 1);
    int pcx = ((cx * 8 - win_now.hs[r]) >> 3) & (w - 1);
    return map_index(pcx, pcy, w);
}

static void window_cell(const vdp_frame_t *f, int cx, int r)
{
    int i = window_target(f, cx, r);
    if (i < 0) return;
    covered[i] = 1;
    set_cell(0, i, nt_word(f->vram, win_now.base + (uint32_t)(r * win_now.w + cx) * 2));
}

static void window_all(const vdp_frame_t *f)
{
    for (int r = 0; r < 30; r++)
        for (int cx = win_now.from[r] >> 3; cx < (win_now.to[r] + 7) >> 3; cx++) window_cell(f, cx, r);
}

/* give the covered cells back to plane A */
static void uncover(const vdp_frame_t *f)
{
    int w = plane_w(f, 0), h = plane_h(f, 0), mw = f->plane[0].w;
    for (int i = 0; i < w * h; i++) {
        if (!covered[i]) continue;
        covered[i] = 0;
        int b = i >> 10, cy = (b / (w >> 5)) * 32 + ((i >> 5) & 31), cx = (b % (w >> 5)) * 32 + (i & 31);
        set_cell(0, i, nt_word(f->vram, f->plane[0].base + (uint32_t)(cy * mw + cx) * 2));
    }
}

static void compose_cells(const vdp_frame_t *f, int p, int from, int to)   /* name table entries */
{
    int w = plane_w(f, p), h = plane_h(f, p), mw = f->plane[p].w;
    for (int k = from; k < to; k++) {
        int cy = k / mw, cx = k % mw;
        if (cx >= w || cy >= h) continue;
        int i = map_index(cx, cy, w);
        if (p == 0 && covered[i]) continue;
        set_cell(p, i, nt_word(f->vram, f->plane[p].base + (uint32_t)k * 2));
    }
}

/* the dirty 32-byte pieces of VRAM, found this frame */
static uint16_t dirty[2048];
static int ndirty;

static void compose_planes(const vdp_frame_t *f)
{
    window_place(f);
    int moved = memcmp(&win_now, &win_was, sizeof win_now) != 0;
    for (int p = 0; p < 2; p++) {
        int n = f->plane[p].w * f->plane[p].h;
        if (f->plane[p].base != plane_was[p].base || f->plane[p].w != plane_was[p].w || f->plane[p].h != plane_was[p].h) {
            plane_was[p].base = f->plane[p].base; plane_was[p].w = f->plane[p].w; plane_was[p].h = f->plane[p].h;
            if (p == 0) { memset(covered, 0, sizeof covered); moved = 1; }
            compose_cells(f, p, 0, n);
            continue;
        }
        uint32_t b = f->plane[p].base;
        for (int i = 0; i < ndirty; i++) {
            int k = (int)((dirty[i] * 32u - b) & 0xFFFF) / 2;     /* first entry in that piece */
            if (k < n) compose_cells(f, p, k, k + 16 < n ? k + 16 : n);
        }
    }
    if (moved) {
        uncover(f);
        if (win_now.on) window_all(f);
    } else if (win_now.on) {                   /* the window's own entries the game wrote */
        int n = 30 * win_now.w;
        for (int i = 0; i < ndirty; i++) {
            int k = (int)((dirty[i] * 32u - win_now.base) & 0xFFFF) / 2;
            for (int j = k; j < k + 16 && j < n; j++) window_cell(f, j % win_now.w, j / win_now.w);
        }
    }
    win_was = win_now;
}

/* ---- sprites ---- */

/* DS sprite shape and size for w x h cells (1, 2 or 4 each) */
static uint16_t obj_shape(int w, int h, uint16_t *size)
{
    if (w == h) { *size = w == 1 ? 0 : w == 2 ? 1 : 2; return ATTR0_SQUARE; }
    if (w > h) { *size = (w == 2) ? 0 : (h == 1) ? 1 : 2; return ATTR0_WIDE; }
    *size = (h == 2) ? 0 : (w == 1) ? 1 : 2;
    return ATTR0_TALL;
}

static int nobj;

/* a sprite's attributes: (x, y) the DS box's top left */
static void put_obj(int x, int y, int W, int H, int pal, int prio, int hf, int vf, int unit)
{
    uint16_t size, shape = obj_shape(W, H, &size);
    uint16_t *o = &oam[nobj++ * 4];
    o[0] = (uint16_t)((y & 0xFF) | ATTR0_COLOR_16 | shape);
    o[1] = (uint16_t)((x & 0x1FF) | hf << 12 | vf << 13 | size << 14);
    o[2] = (uint16_t)(unit | ATTR2_PRIORITY(prio) | ATTR2_PALETTE(pal));
}

/* 1:1: the Mega Drive's sprites, the hardware flipping them */
static void sprites_1to1(const vdp_frame_t *f)
{
    for (int i = 0; i < f->sprite_count && nobj < 128; i++) {
        const vdp_sprite_t *sp = &f->sprite[i];
        int x = sp->x - view_x, y = sp->y - view_y;
        if (x >= VIEW_W || x + sp->w * 8 <= 0 || y >= VIEW_H || y + sp->h * 8 <= 0) continue;
        int W = sp->w == 3 ? 4 : sp->w, H = sp->h == 3 ? 4 : sp->h;   /* DS sizes: 1, 2, 4 */
        int units = (W * H + 3) / 4;
        if (obj_units + units > OBJ_UNITS) break;
        int hf = (sp->attr >> 11) & 1, vf = (sp->attr >> 12) & 1;
        if (hf) x -= (W - sp->w) * 8;          /* the padding flips to the other side */
        if (vf) y -= (H - sp->h) * 8;
        uint32_t *d = &obj_tiles[obj_units * 32];
        int tile = sp->attr & 0x7FF;
        for (int r = 0; r < H; r++)
            for (int c = 0; c < W; c++, d += 8) {
                if (r < sp->h && c < sp->w) memcpy(d, tiles[(tile + c * sp->h + r) & 0x7FF], 32);
                else memset(d, 0, 32);
            }
        put_obj(x, y, W, H, (sp->attr >> 13) & 3, (sp->attr & 0x8000) ? 0 : 2, hf, vf, obj_units);
        obj_units += units;
    }
}

/* ---- scaled: sprites and high cells shrunk in software ----
 * The backgrounds drop the same columns and lines everywhere: screen pixel
 * x shows the game's x * 5/4, line l the game's line l * 7/6 (rounded
 * down). Affine sprites would drop their own, about their middles: rows
 * go missing in each, and a sprite built of pieces (the first boss) shows
 * its seams. So sprites and high cells are shrunk here on the same grid and
 * shown as plain sprites: pieces meet as they should.
 *
 * On that grid a sprite shrinks the same way wherever it is, but for where
 * it is in 5 columns and 7 lines, so a shrunk sprite is kept (a small cache)
 * and used again while its tiles, flips and that place are the same. */
static inline int game_x(int sx) { return (sx * 5) >> 2; }
static inline int game_y(int sy) { return sy >= 0 ? sy * 7 / 6 : -((-sy * 7 + 5) / 6); }

/* the first screen pixel whose game pixel is at or after g */
static int screen_x(int g) { int s = g >= 0 ? (g * 4 + 4) / 5 : -((-g * 4) / 5); while (game_x(s) < g) s++; while (game_x(s - 1) >= g) s--; return s; }
static int screen_y(int g) { int s = g >= 0 ? (g * 6 + 6) / 7 : -((-g * 6) / 7); while (game_y(s) < g) s++; while (game_y(s - 1) >= g) s--; return s; }

/* A sprite (or run of cells), w x h game pixels (up to 32x32) at gx, gy,
 * shrunk into sprite tiles at d: its screen box from (*sx0, *sy0), W x H
 * cells. row(ctx, y, words) gives its row y as up to 4 tile rows, left to
 * right, flips done.
 *
 * On the grid, shrinking is leaving out the game's columns at 4 (mod 5)
 * and lines at 6 (mod 7): so a row is the kept runs of 4 columns, put
 * together 4 pixels (16 bits) at a time. */
typedef void (*rows_fn)(const void *ctx, int y, uint32_t words[4]);
typedef struct { int16_t sx0, sy0; uint8_t W, H, units; } shrunk_t;

static inline uint32_t nibbles4(const uint32_t *words, int n)      /* columns n..n+3 */
{
    int i = n >> 3, sh = (n & 7) * 4;
    uint32_t v = words[i] >> sh;
    if (sh > 16) v |= words[i + 1] << (32 - sh);
    return v & 0xFFFF;
}

ITCM_CODE ARM_CODE static int shrink(int gx, int gy, int w, int h, rows_fn row, const void *ctx, uint32_t *d, shrunk_t *o)
{
    int sx0 = screen_x(gx), sy0 = screen_y(gy);
    int ow = screen_x(gx + w) - sx0, oh = screen_y(gy + h) - sy0;
    if (ow <= 0 || oh <= 0) return 0;
    int W = (ow + 7) >> 3, H = (oh + 7) >> 3;
    if (W == 3) W = 4;
    if (H == 3) H = 4;
    int units = (W * H + 3) / 4;
    memset(d, 0, (size_t)units * 128);
    int first = (4 - ((gx % 5) + 5) % 5 + 5) % 5;    /* the first column left out */
    int skip = (6 - ((gy % 7) + 7) % 7 + 7) % 7;     /* the first line left out */
    for (int r = 0, y = 0; r < h; r++) {
        if (r % 7 == skip) continue;
        uint32_t words[5] = { 0, 0, 0, 0, 0 };
        row(ctx, r, words);
        uint32_t *out = &d[((y >> 3) * W) * 8 + (y & 7)];
        int p = 0;                             /* the screen column (in the box) */
        for (int c = first ? 0 : 1, n = first ? first : 4; c < w; c += n + 1, n = 4) {
            if (n > w - c) n = w - c;
            uint32_t v = nibbles4(words, c) & ((1u << (n * 4)) - 1);
            int t = p >> 3, sh = (p & 7) * 4;
            out[t * 8] |= v << sh;
            if (sh > 16) out[(t + 1) * 8] |= v >> (32 - sh);
            p += n;
        }
        y++;
    }
    o->sx0 = (int16_t)sx0; o->sy0 = (int16_t)sy0; o->W = (uint8_t)W; o->H = (uint8_t)H; o->units = (uint8_t)units;
    return 1;
}

/* a shrunk sprite to show at (x, y): its tiles, copied in, and its attributes */
static void show_shrunk(const shrunk_t *o, int x, int y, const uint32_t *data, int pal)
{
    if (x >= VIEW_W || x + o->W * 8 <= 0 || y >= VIEW_H || y + o->H * 8 <= 0) return;
    if (nobj >= 128 || obj_units + o->units > OBJ_UNITS) return;
    if (data) memcpy(&obj_tiles[obj_units * 32], data, (size_t)o->units * 128);
    put_obj(x, y, o->W, o->H, pal, 2, 0, 0, obj_units);
    obj_units += o->units;
}

ITCM_CODE ARM_CODE static void sprite_rows(const void *ctx, int y, uint32_t words[4])
{
    const vdp_sprite_t *sp = ctx;
    int hf = (sp->attr >> 11) & 1, vf = (sp->attr >> 12) & 1, tile = sp->attr & 0x7FF;
    int r = y >> 3, sr = vf ? sp->h - 1 - r : r, ty = vf ? 7 - (y & 7) : (y & 7);
    for (int c = 0; c < sp->w; c++) {
        int sc = hf ? sp->w - 1 - c : c;
        uint32_t w = tiles[(tile + sc * sp->h + sr) & 0x7FF][ty];
        words[c] = hf ? flip_row(w) : w;
    }
}

/* the cache of shrunk sprites */
#define SCACHE 128
static struct {
    uint16_t attr;                     /* tile and flips (bits 0-12) */
    uint8_t w, h, px, py, ok;          /* size in cells, place in 5 columns and 7 lines */
    uint32_t ver;                      /* its tiles' versions, summed */
    shrunk_t o;                        /* (shrunk at px, py) */
    uint32_t data[16 * 8];
} scache[SCACHE];
static uint8_t scache_next[SCACHE / 2];  /* (which of a pair goes next) */

/* scaled: a Mega Drive sprite */
ITCM_CODE ARM_CODE static void sprite_scaled(const vdp_sprite_t *sp)
{
    if (sp->x >= 320 || sp->x + sp->w * 8 <= 0 || sp->y >= 224 || sp->y + sp->h * 8 <= 0) return;
    int px = ((sp->x % 5) + 5) % 5, py = ((sp->y % 7) + 7) % 7;
    int tile = sp->attr & 0x7FF, n = sp->w * sp->h;
    uint32_t ver = 0;
    for (int i = 0; i < n; i++) ver += (uint32_t)tile_ver[(tile + i) & 0x7FF] * (uint32_t)(i + 1);
    uint16_t attr = sp->attr & 0x1FFF;
    /* two places it may be (the older one goes) */
    unsigned k = (((unsigned)attr * 31u + (unsigned)(px * 7 + py) * 131u + (unsigned)(sp->w * 4 + sp->h)) % (SCACHE / 2)) * 2;
    __typeof__(scache[0]) *e = NULL;
    for (int j = 0; j < 2; j++) {
        __typeof__(scache[0]) *c = &scache[k + j];
        if (c->ok && c->attr == attr && c->w == sp->w && c->h == sp->h && c->px == px && c->py == py && c->ver == ver) { e = c; break; }
    }
    if (!e) {
        e = &scache[k + scache_next[k / 2]];
        scache_next[k / 2] ^= 1;
        e->ok = 0;
        if (!shrink(px, py, sp->w * 8, sp->h * 8, sprite_rows, sp, e->data, &e->o)) return;
        e->attr = attr; e->w = (uint8_t)sp->w; e->h = (uint8_t)sp->h; e->px = (uint8_t)px; e->py = (uint8_t)py;
        e->ver = ver; e->ok = 1;
    }
    /* (sp->x - px is a multiple of 5 game columns: 4 screen ones; likewise 7 lines: 6) */
    show_shrunk(&e->o, (sp->x - px) / 5 * 4 + e->o.sx0, (sp->y - py) / 7 * 6 + e->o.sy0, e->data, (sp->attr >> 13) & 3);
}

typedef struct { const uint32_t *t[4]; uint8_t hf[4], vf[4]; } run_t;   /* a run of high cells */
ITCM_CODE ARM_CODE static void run_rows(const void *ctx, int y, uint32_t words[4])
{
    const run_t *r = ctx;
    for (int c = 0; c < 4; c++) {
        if (!r->t[c]) { words[c] = 0; continue; }
        uint32_t w = r->t[c][r->vf[c] ? 7 - y : y];
        words[c] = r->hf[c] ? flip_row(w) : w;
    }
}

/* scaled: plane p's high cells on the screen, as sprites of up to 4 cells
 * in a row (one palette each) */
static void high_cells_scaled(const vdp_frame_t *f, int p)
{
    if (!high_count[p]) return;
    int w = plane_cw, h = plane_ch;
    int vs = f->vscroll[p][f->vscroll_columns ? 10 : 0];   /* (column vscroll: the middle column's) */
    const uint16_t *hi = maps[p];
    for (int pr = vs >> 3; pr <= (vs + 223) >> 3; pr++) {
        int y = pr * 8 - vs;                   /* the row's top on the game's screen */
        int line = clamp(y + 4, 0, f->height - 1);
        int px0 = (-f->hscroll[p][line]) & (w * 8 - 1);
        int fx = px0 & 7, cx0 = px0 >> 3, cy = pr & (h - 1);
        for (int i = 0; i <= 40;) {
            uint16_t e = hi[map_index((cx0 + i) & (w - 1), cy, w)];
            if (!e) { i++; continue; }
            run_t run;                         /* a run of high cells with the same palette */
            memset(&run, 0, sizeof run);
            int n = 0;
            for (; n < 4 && i + n <= 40; n++) {
                uint16_t ce = hi[map_index((cx0 + i + n) & (w - 1), cy, w)];
                if (!ce || (ce >> 12) != (e >> 12)) break;
                int g = cache[p].gen_of[ce & 0x3FF];
                run.t[n] = g == 0xFFFF ? NULL : tiles[g];
                run.hf[n] = (ce >> 10) & 1; run.vf[n] = (ce >> 11) & 1;
            }
            if (nobj >= 128 || obj_units + 1 > OBJ_UNITS) return;
            shrunk_t o;
            if (shrink(i * 8 - fx, y, n * 8, 8, run_rows, &run, &obj_tiles[obj_units * 32], &o))
                show_shrunk(&o, o.sx0, o.sy0, NULL, (e >> 12) & 3);
            i += n;
        }
    }
}

/* ---- scroll ---- */
static void scroll_1to1(const vdp_frame_t *f)
{
    int col = clamp((view_x + VIEW_W / 2) >> 4, 0, 19);
    int vs[2];
    for (int p = 0; p < 2; p++) vs[p] = f->vscroll_columns ? f->vscroll[p][col] : f->vscroll[p][0];
    for (int l = 0; l <= VIEW_H; l++) {
        int gl = l + view_y;
        if (gl >= f->height) gl = f->height - 1;
        uint32_t *e = &hdma_build[l * 4];
        for (int p = 0; p < 2; p++) {
            uint32_t v = (uint32_t)((view_x - f->hscroll[p][gl]) & 0x1FF) |
                         (uint32_t)((view_y + vs[p]) & 0x1FF) << 16;
            e[p] = v; e[p + 2] = v;
        }
    }
}

/* scaled: line l shows the game's line l * 7/6; the affine
 * backgrounds' reference point for it is (-hscroll, line + vscroll). A
 * table per background (a DMA channel each): X, Y a line */
#define HS_TABLE(p) (&hdma_build[(p) * (VIEW_H + 1) * 2])
static void scroll_scaled(const vdp_frame_t *f)
{
    for (int p = 0; p < 2; p++) {
        int vs = f->vscroll[p][f->vscroll_columns ? 10 : 0];
        uint32_t *e = HS_TABLE(p);
        for (int l = 0; l <= VIEW_H; l++, e += 2) {
            int gl = game_y(l);
            if (gl >= f->height) gl = f->height - 1;
            e[0] = (uint32_t)(-f->hscroll[p][gl] * 256);
            e[1] = (uint32_t)((gl + vs) * 256);
        }
    }
}

/* ---- each frame ---- */

/* Frame skipping: the game's frame n is due at refresh due + n; a frame that
 * comes after its refresh isn't drawn (at most 3 in a row), so the game
 * keeps its speed if drawing can't. */
static int due;
static int skipped;
int video_skipped;                     /* (a count, for the HUD) */

static void start_again(void)          /* a new layout: the caches and maps afresh */
{
    for (int p = 0; p < 2; p++) cache_reset(&cache[p]);
    memset(cell_slot, 0, sizeof cell_slot);
    memset(maps, 0, sizeof maps);
    memset(high_count, 0, sizeof high_count);
    memset(covered, 0, sizeof covered);
    memset(plane_was, 0, sizeof plane_was);
    memset(&win_was, 0xFF, sizeof win_was);
    fresh = 1;
}

void video_frame(const vdp_frame_t *f)
{
    uint32_t t0 = prof_now();
    due++;
    int late = vblank_count - due;
    if (late > 8 || late < -2) { due = vblank_count; late = 0; }   /* (a pause, a load: start again) */
    if (late > 0 && skipped < 3 && pending) {  /* behind, and the last one still waits: */
        skipped++; video_skipped++;            /* skip this one (VRAM's changes wait for the next) */
        return;
    }
    while (pending) swiWaitForVBlank();        /* the last frame isn't on the screen yet */
    uint32_t t1 = prof_now();
    prof_add(PROF_WAIT, (uint16_t)(t1 - t0));

    /* the tiles the game wrote (and, from them, the name table pieces) */
    ndirty = 0;
    for (int t = 0; t < 2048; t++)
        if (vdp_tile_dirty[t]) {
            vdp_tile_dirty[t] = 0;
            dirty[ndirty++] = (uint16_t)t;
            convert(t);
            for (int p = 0; p < 2; p++) if (cache[p].slot_of[t]) enqueue(&cache[p], cache[p].slot_of[t]);
        }
    int want = view_mode == VIEW_SCALED;
    if (want != layout) { layout = want; start_again(); }
    plane_cw = plane_w(f, 0) > 32 ? 64 : 32;
    plane_ch = plane_h(f, 0) > 32 ? 64 : 32;
    bgsize = plane_cw == 64 ? (plane_ch == 64 ? BG_64x64 : BG_64x32) : (plane_ch == 64 ? BG_32x64 : BG_32x32);
    map_words = plane_cw * plane_ch / 2;
    compose_planes(f);                         /* (even blanked: it follows the name tables' writes) */
    display_on = f->display;
    nobj = 0;
    obj_units = 0;
    if (display_on) {
        if (layout) {
            for (int i = 0; i < f->sprite_count; i++)
                if (f->sprite[i].attr & 0x8000) sprite_scaled(&f->sprite[i]);
            high_cells_scaled(f, 0);
            high_cells_scaled(f, 1);
            for (int i = 0; i < f->sprite_count; i++)
                if (!(f->sprite[i].attr & 0x8000)) sprite_scaled(&f->sprite[i]);
            scroll_scaled(f);
        } else {
            update_view(f);
            sprites_1to1(f);
            scroll_1to1(f);
        }
        for (int i = 0; i < 64; i++) pal[i] = game_pal[i] = f->palette[i];
        pal[0] = f->palette[f->backdrop & 63];
    }
    for (int n = nobj; n < 128; n++) oam[n * 4 + 0] = ATTR0_DISABLED;
    skipped = 0;
    prof_add(PROF_VIDEO, prof_since(t1));
    pending = 1;
}

/* ---- at VBlank ---- */
static void copy32(volatile uint32_t *d, const uint32_t *s, int n)
{
    while (n--) *d++ = *s++;
}

static void start_hdma(void)
{
    DMA_CR(0) = 0;
    DMA_CR(2) = 0;
    if (shown_layout == 1) {                   /* scaled: BG2's and BG3's X and Y, a table each */
        const uint32_t *t2 = hdma_live, *t3 = &hdma_live[(VIEW_H + 1) * 2];
        REG_BG2X = (int32_t)t2[0]; REG_BG2Y = (int32_t)t2[1];   /* line 0 */
        REG_BG3X = (int32_t)t3[0]; REG_BG3Y = (int32_t)t3[1];
        DMA_SRC(0) = (uint32_t)&t2[2];
        DMA_DEST(0) = (uint32_t)&REG_BG2X;
        DMA_CR(0) = DMA_ENABLE | DMA_REPEAT | DMA_START_HBL | DMA_32_BIT | DMA_DST_RESET | 2;
        DMA_SRC(2) = (uint32_t)&t3[2];
        DMA_DEST(2) = (uint32_t)&REG_BG3X;
        DMA_CR(2) = DMA_ENABLE | DMA_REPEAT | DMA_START_HBL | DMA_32_BIT | DMA_DST_RESET | 2;
        return;
    }
    copy32((volatile uint32_t *)&REG_BG0HOFS, hdma_live, 4);   /* line 0 */
    DMA_SRC(0) = (uint32_t)&hdma_live[4];
    DMA_DEST(0) = (uint32_t)&REG_BG0HOFS;
    DMA_CR(0) = DMA_ENABLE | DMA_REPEAT | DMA_START_HBL | DMA_32_BIT | DMA_DST_RESET | 4;
}

/* 4-bit tile rows (a word each) as 8-bit pixels (two words each) */
static void send_tile8(volatile uint32_t *d, const uint32_t *s)
{
    for (int y = 0; y < 8; y++) {
        uint32_t w = s[y];
        d[2 * y] = (w & 0xF) | (w >> 4 & 0xF) << 8 | (w >> 8 & 0xF) << 16 | (w >> 12 & 0xF) << 24;
        w >>= 16;
        d[2 * y + 1] = (w & 0xF) | (w >> 4 & 0xF) << 8 | (w >> 8 & 0xF) << 16 | (w >> 12 & 0xF) << 24;
    }
}

static uint16_t ext_pal_sent[64];       /* the extended palettes' colours as last set */
static int ext_pal_ok;

static void commit(void)
{
    static const uint32_t zero[16];
    if (layout != shown_layout) {
        shown_layout = layout;
        ext_pal_ok = 0;
    }
    if (fresh) {                               /* (slot 0 is the empty tile) */
        fresh = 0;
        if (layout) {
            for (int p = 0; p < 2; p++) copy32((volatile uint32_t *)BG_TILE_RAM(S_CHAR(p)), zero, 16);
        } else {
            copy32((volatile uint32_t *)BG_TILE_RAM(CHAR_A), zero, 8);
            copy32((volatile uint32_t *)BG_TILE_RAM(CHAR_B), zero, 8);
        }
    }
    if (!display_on) {
        REG_DISPCNT = MODE_0_2D;               /* (backdrop only) */
        BG_PALETTE[0] = 0;
        return;
    }
    /* the tiles */
    for (int p = 0; p < 2; p++) {
        tcache_t *c = &cache[p];
        volatile uint32_t *base = (volatile uint32_t *)BG_TILE_RAM(layout ? S_CHAR(p) : (p ? CHAR_B : CHAR_A));
        for (int i = 0; i < c->nq; i++) {
            int s = c->queue[i];
            c->queued[s] = 0;
            if (c->gen_of[s] == 0xFFFF) continue;
            if (layout) send_tile8(base + s * 16, tiles[c->gen_of[s]]);
            else copy32(base + s * 8, tiles[c->gen_of[s]], 8);
        }
        c->nq = 0;
    }
    /* the maps */
    if (maps_changed) {
        maps_changed = 0;
        if (layout) {                          /* the low maps, 64x64 in rows (repeating the plane to fill it) */
            for (int p = 0; p < 2; p++) {
                volatile uint16_t *m = (volatile uint16_t *)BG_MAP_RAM(S_MAP(p));
                for (int y = 0; y < 64; y++)
                    for (int x = 0; x < 64; x += 2) {
                        const uint16_t *src = maps[p + 2];
                        uint16_t a = src[map_index(x & (plane_cw - 1), y & (plane_ch - 1), plane_cw)];
                        uint16_t b = src[map_index((x + 1) & (plane_cw - 1), y & (plane_ch - 1), plane_cw)];
                        *(volatile uint32_t *)&m[y * 64 + x] = (uint32_t)a | (uint32_t)b << 16;
                    }
            }
        } else {
            DC_FlushRange(maps, sizeof maps);
            for (int b = 0; b < 4; b++) dmaCopyWords(1, maps[b], BG_MAP_RAM(MAP_BASE(b)), (uint32_t)map_words * 4);
        }
    }
    /* the sprites */
    if (obj_units) {
        DC_FlushRange(obj_tiles, (uint32_t)obj_units * 128);
        dmaCopyWords(1, obj_tiles, SPRITE_GFX, (uint32_t)obj_units * 128);
    }
    copy32((volatile uint32_t *)OAM, (const uint32_t *)oam, 256);
    for (int i = 0; i < 64; i++) BG_PALETTE[i] = SPRITE_PALETTE[i] = pal[i];
    memcpy(hdma_live, hdma_build, sizeof hdma_live);
    DC_FlushRange(hdma_live, sizeof hdma_live);
    if (layout) {
        /* the extended palettes (palette n of BG2's and BG3's: the game's line n) */
        if (!ext_pal_ok || memcmp(ext_pal_sent, game_pal, sizeof ext_pal_sent)) {
            vramSetBankF(VRAM_F_LCD);
            volatile uint16_t *ext = (volatile uint16_t *)VRAM_F;
            for (int slot = 0; slot < 2; slot++)
                for (int l = 0; l < 4; l++)
                    for (int c = 0; c < 16; c++) ext[slot * 4096 + l * 256 + c] = game_pal[l * 16 + c];
            vramSetBankF(VRAM_F_BG_EXT_PALETTE_SLOT23);
            memcpy(ext_pal_sent, game_pal, sizeof ext_pal_sent);
            ext_pal_ok = 1;
        }
        for (int p = 0; p < 2; p++)
            BGCTRL[2 + p] = (uint16_t)(BG_RS_64x64 | BG_WRAP_ON | BG_MAP_BASE(S_MAP(p)) |
                                       BG_TILE_BASE(S_CHAR(p)) | BG_PRIORITY(2 + p));
        REG_BG2PA = REG_BG3PA = SCALE_X;
        REG_BG2PB = REG_BG3PB = 0;
        REG_BG2PC = REG_BG3PC = 0;
        REG_BG2PD = REG_BG3PD = SCALE_Y;
        REG_DISPCNT = MODE_5_2D | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE |
                      DISPLAY_SPR_1D | DISPLAY_SPR_1D_SIZE_128 | DISPLAY_BG_EXT_PALETTE;
    } else {
        for (int b = 0; b < 4; b++)
            BGCTRL[b] = (uint16_t)(bgsize | BG_COLOR_16 | BG_MAP_BASE(MAP_BASE(b)) |
                                   BG_TILE_BASE((b & 1) ? CHAR_B : CHAR_A) | BG_PRIORITY(b));
        REG_DISPCNT = MODE_0_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE |
                      DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D | DISPLAY_SPR_1D_SIZE_128;
    }
}

static void on_vblank_irq(void)
{
    vblank_count++;
    if (pending) {
        uint32_t t = prof_now();
        commit();
        prof_add(PROF_IRQ, prof_since(t));
        frames_shown++;
        pending = 0;
    }
    start_hdma();
}

void video_init(void)
{
    videoSetMode(MODE_0_2D);
    vramSetBankA(VRAM_A_MAIN_BG_0x06000000);
    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
    vramSetBankE(VRAM_E_MAIN_SPRITE);
    vramSetBankF(VRAM_F_BG_EXT_PALETTE_SLOT23);
    lcdMainOnTop();
    memset(BG_GFX, 0, 256 * 1024);
    for (int p = 0; p < 2; p++) cache_reset(&cache[p]);
    for (int i = 0; i < 128; i++) OAM[i * 4] = ATTR0_DISABLED;
    irqSet(IRQ_VBLANK, on_vblank_irq);
    irqEnable(IRQ_VBLANK);
}
