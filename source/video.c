/*
 * The top screen: the game's frame drawn by the DS's main 2D engine.
 *
 * The game hands over each frame decoded (vdp_frame_t: the VDP's planes,
 * scroll, window, sprites and palette). The DS has the same kinds of things -
 * tiled backgrounds, sprites, 16-colour palettes - so the frame is translated,
 * not drawn pixel by pixel:
 *
 *   BG0  plane A, high-priority cells      (priority 0)
 *   BG1  plane B, high-priority cells      (priority 1)
 *   BG2  plane A, low-priority cells       (priority 2)
 *   BG3  plane B, low-priority cells       (priority 3)
 *   OBJ  sprites: high priority 0, low priority 2
 *
 * which keeps the Mega Drive's order (high sprites, high A, high B, low
 * sprites, low A, low B, backdrop). A cell's priority picks which of its
 * plane's two backgrounds it goes on; the other gets an empty cell.
 *
 * Tiles: the Mega Drive has 2048 tile numbers, a DS background 1024, so each
 * plane has a cache of 1024 DS tiles (slot 0 is kept empty), filled with the
 * tiles its name table uses; a tile is re-sent when the game rewrites it
 * (vdp_tile_dirty). A plane uses at most ~550 different tiles at once.
 *
 * Scroll: per line, by HBlank DMA into the four BGxHOFS/VOFS registers.
 * Column vscroll (one boss) uses the column under the middle of the view.
 * The window (title, menus, cutscenes) is written into plane A's cells.
 *
 * The DS screen is 256x192 and the game's 320x224, so the screen shows a
 * part of it that follows the player (Select: or a fixed part).
 *
 * Everything is built into buffers in main RAM while the game runs, and
 * copied to the hardware at the DS's VBlank (an interrupt), so the game is
 * never held up by the display unless it is ahead of it.
 */
#include <string.h>
#include "dsi.h"

#define VIEW_W 256
#define VIEW_H 192

/* Main background VRAM (bank A, 128 KB): BG n's map at screen base n*4
 * (8 KB each: room for 64x64); plane A's tiles at char base 2 (32 KB), plane
 * B's at char base 4. */
#define MAP_BASE(n) ((n) * 4)
#define CHAR_A 2
#define CHAR_B 4

/* ---- Mega Drive tiles in DS order ---- */
static uint32_t conv[2048][8];         /* left pixel in the low nibble */

static void convert(int t)
{
    const uint8_t *s = &vdp_vram[t * 32];
    for (int i = 0; i < 8; i++, s += 4) {
        uint32_t w = s[0] | s[1] << 8 | s[2] << 16 | (uint32_t)s[3] << 24;
        conv[t][i] = ((w >> 4) & 0x0F0F0F0F) | ((w & 0x0F0F0F0F) << 4);
    }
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
static uint16_t maps[4][64 * 64];
static uint16_t bgsize;                /* BG_32x32 etc. (both planes are the same size) */
static int map_words;                  /* of each map to send */
static uint16_t pal[256];              /* BG and OBJ: 4 palettes of 16 */
static uint16_t oam[128 * 4];
#define OBJ_UNITS 384                  /* 128-byte units of sprite tiles (48 KB) */
static uint32_t obj_tiles[OBJ_UNITS * 32];
static int obj_units;
static int display_on;
static uint32_t hdma_build[(VIEW_H + 1) * 4], hdma_live[(VIEW_H + 1) * 4];
static volatile int pending;           /* a frame is built and waits for VBlank */
int frames_shown;
volatile int vblank_count;
static uint16_t game_pal[64];          /* the game's colours as they are */
const uint16_t *video_game_palette(void) { return game_pal; }

/* ---- the view: which 256x192 of the 320x224 ---- */
static int view_x = 32, view_y = 16;
static int view_mode;                  /* 0 follow the player, 1 top, 2 middle, 3 bottom */
int video_view_x(void) { return view_x; }
int video_view_y(void) { return view_y; }
void video_cycle_view(void) { view_mode = (view_mode + 1) & 3; }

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
    if (view_mode == 0 && follow) {
        /* keep the player in the middle half of the view */
        int px = p->x - gi.camera_x, py = p->y - gi.camera_y;
        if (px < view_x + 80) view_x = px - 80;
        if (px > view_x + VIEW_W - 80) view_x = px - (VIEW_W - 80);
        if (py < view_y + 64) view_y = py - 64;
        if (py > view_y + VIEW_H - 64) view_y = py - (VIEW_H - 64);
    } else {
        view_x = maxx / 2;
        view_y = view_mode == 1 ? 0 : view_mode == 3 ? maxy : maxy / 2;
    }
    view_x = clamp(view_x, 0, maxx);
    view_y = clamp(view_y, 0, maxy);
}

/* ---- building a frame ----
 * The planes' cells are kept in step with the name tables: a cell is
 * redone when the game writes its name table entry (vdp_tile_dirty covers
 * all of VRAM, name tables too), or all of a plane's when it moves or
 * changes size. */
static inline int map_index(int cx, int cy, int w)
{
    return ((cy >> 5) * (w >> 5) + (cx >> 5)) * 1024 + (cy & 31) * 32 + (cx & 31);
}

static uint16_t cell_slot[2][64 * 64]; /* by map index */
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

/* DS sprite shape and size for w x h cells (1, 2 or 4 each) */
static uint16_t obj_shape(int w, int h, uint16_t *size)
{
    if (w == h) { *size = w == 1 ? 0 : w == 2 ? 1 : 2; return ATTR0_SQUARE; }
    if (w > h) { *size = (w == 2) ? 0 : (h == 1) ? 1 : 2; return ATTR0_WIDE; }
    *size = (h == 2) ? 0 : (w == 1) ? 1 : 2;
    return ATTR0_TALL;
}

static void compose_sprites(const vdp_frame_t *f)
{
    int n = 0;
    obj_units = 0;
    for (int i = 0; i < f->sprite_count && n < 128; i++) {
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
                if (r < sp->h && c < sp->w) memcpy(d, conv[(tile + c * sp->h + r) & 0x7FF], 32);
                else memset(d, 0, 32);
            }
        uint16_t size;
        uint16_t shape = obj_shape(W, H, &size);
        oam[n * 4 + 0] = (uint16_t)((y & 0xFF) | ATTR0_COLOR_16 | shape);
        oam[n * 4 + 1] = (uint16_t)((x & 0x1FF) | hf << 12 | vf << 13 | size << 14);
        oam[n * 4 + 2] = (uint16_t)(obj_units | ATTR2_PRIORITY((sp->attr & 0x8000) ? 0 : 2) |
                                    ATTR2_PALETTE((sp->attr >> 13) & 3));
        obj_units += units;
        n++;
    }
    for (; n < 128; n++) oam[n * 4 + 0] = ATTR0_DISABLED;
}

static void compose_scroll(const vdp_frame_t *f)
{
    int col = (view_x + VIEW_W / 2) >> 4;
    if (col > 19) col = 19;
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

void video_frame(const vdp_frame_t *f)
{
    uint32_t t0 = prof_now();
    while (pending) swiWaitForVBlank();        /* the last frame isn't on the screen yet */
    uint32_t t1 = prof_now();
    prof_add(PROF_WAIT, t1 - t0);
    ndirty = 0;
    for (int t = 0; t < 2048; t++)
        if (vdp_tile_dirty[t]) {
            vdp_tile_dirty[t] = 0;
            dirty[ndirty++] = (uint16_t)t;
            convert(t);
            for (int p = 0; p < 2; p++) if (cache[p].slot_of[t]) enqueue(&cache[p], cache[p].slot_of[t]);
        }
    int w = f->plane[0].w > 32 ? 64 : 32, h = f->plane[0].h > 32 ? 64 : 32;
    bgsize = w == 64 ? (h == 64 ? BG_64x64 : BG_64x32) : (h == 64 ? BG_32x64 : BG_32x32);
    map_words = w * h / 2;
    compose_planes(f);                         /* (even blanked: it follows the name tables' writes) */
    display_on = f->display;
    if (display_on) {
        update_view(f);
        compose_sprites(f);
        compose_scroll(f);
        for (int i = 0; i < 64; i++) pal[i] = game_pal[i] = f->palette[i];
        pal[0] = f->palette[f->backdrop & 63];
    }
    prof_add(PROF_VIDEO, prof_now() - t1);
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
    copy32((volatile uint32_t *)&REG_BG0HOFS, hdma_live, 4);   /* line 0 */
    DMA_SRC(0) = (uint32_t)&hdma_live[4];
    DMA_DEST(0) = (uint32_t)&REG_BG0HOFS;
    DMA_CR(0) = DMA_ENABLE | DMA_REPEAT | DMA_START_HBL | DMA_32_BIT | DMA_DST_RESET | 4;
}

static void commit(void)
{
    if (!display_on) {
        REG_DISPCNT = MODE_0_2D;               /* (backdrop only) */
        BG_PALETTE[0] = 0;
        return;
    }
    for (int p = 0; p < 2; p++) {
        tcache_t *c = &cache[p];
        uint32_t *base = (uint32_t *)BG_TILE_RAM(p ? CHAR_B : CHAR_A);
        for (int i = 0; i < c->nq; i++) {
            int s = c->queue[i];
            c->queued[s] = 0;
            if (c->gen_of[s] != 0xFFFF) copy32(base + s * 8, conv[c->gen_of[s]], 8);
        }
        c->nq = 0;
    }
    if (maps_changed) {
        DC_FlushRange(maps, sizeof maps);
        for (int b = 0; b < 4; b++) dmaCopyWords(1, maps[b], BG_MAP_RAM(MAP_BASE(b)), (uint32_t)map_words * 4);
        maps_changed = 0;
    }
    if (obj_units) {
        DC_FlushRange(obj_tiles, (uint32_t)obj_units * 128);
        dmaCopyWords(1, obj_tiles, SPRITE_GFX, (uint32_t)obj_units * 128);
    }
    copy32((volatile uint32_t *)OAM, (const uint32_t *)oam, 256);
    for (int i = 0; i < 64; i++) BG_PALETTE[i] = SPRITE_PALETTE[i] = pal[i];
    for (int b = 0; b < 4; b++)
        BGCTRL[b] = (uint16_t)(bgsize | BG_COLOR_16 | BG_MAP_BASE(MAP_BASE(b)) |
                               BG_TILE_BASE((b & 1) ? CHAR_B : CHAR_A) | BG_PRIORITY(b));
    memcpy(hdma_live, hdma_build, sizeof hdma_live);
    DC_FlushRange(hdma_live, sizeof hdma_live);
    REG_DISPCNT = MODE_0_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE |
                  DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D | DISPLAY_SPR_1D_SIZE_128;
}

static void on_vblank_irq(void)
{
    vblank_count++;
    if (pending) {
        commit();
        frames_shown++;
        pending = 0;
    }
    start_hdma();
}

void video_init(void)
{
    videoSetMode(MODE_0_2D);
    vramSetBankA(VRAM_A_MAIN_BG);
    vramSetBankB(VRAM_B_MAIN_SPRITE);
    lcdMainOnTop();
    memset(BG_GFX, 0, 128 * 1024);
    for (int p = 0; p < 2; p++) cache_reset(&cache[p]);
    for (int i = 0; i < 128; i++) OAM[i * 4] = ATTR0_DISABLED;
    irqSet(IRQ_VBLANK, on_vblank_irq);
    irqEnable(IRQ_VBLANK);
}
