/*
 * The bottom screen: a HUD panel, the stage's map, and a status line.
 *
 *   +------------------+ +------------------+
 *   | 1P  0002600 <3x2 | | 2P  0000000 <3x1 |   the players: score, lives,
 *   | [######## ###  ] | | [####          ] |   health as a segmented bar
 *   +------------------+ +------------------+
 *   +---------------------------------------+
 *   |                                       |
 *   |   the map, the stage filling its      |   players, enemies, items
 *   |   height and following the player     |   as dots; the top screen's
 *   |   (R: the whole stage)                |   view as a frame
 *   |                                       |
 *   +---------------------------------------+
 *   DSi mode: 134 MHz, 16 MB                     (the console's mode)
 *   STG1  60/60 g 8 v 1.2 s5.1 b0.8               (L held: rewind)
 *
 * The map (game_level_map) is a cell per 8x8 tile in the tile's main colour.
 * Set pieces and the screens that aren't stages have no map.
 *
 * Sub engine, mode 5: BG3 an 8-bit bitmap (the panel's graphics and the
 * map), BG0 the text console over it. The console's text colours are
 * palette entries 16k+15, so the bitmap's colours keep off those: the
 * game's 64 colours go in the others from 16 up (so the map follows the
 * game's palette), the panel's from 200 up.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsi.h"

/* ---- layout ---- */
#define CARD_Y 1
#define CARD_H 42
#define AREA_X 2                       /* the map's inside (x a multiple of 4: DMA by rows) */
#define AREA_Y 48
#define AREA_W 252
#define AREA_H 126
#define BAR_W 108                      /* health bar */

/* ---- colours (bitmap palette entries; none is 16k+15) ---- */
enum {
    COL_BACK = 0,                      /* (transparent: the backdrop) */
    COL_PANEL = 200, COL_EDGE, COL_EDGE_LIT, COL_MAPBACK,
    COL_BAR_BACK, COL_BAR_GREEN, COL_BAR_YELLOW, COL_BAR_RED, COL_BAR_TICK, COL_HEART,
};
static uint8_t game_col[64];           /* the game's colour n is entry game_col[n] */

/* console colours: ESC[3<n>m uses palette n's entry 15 (we set what they look like) */
#define T_GOLD "\x1b[33m"
#define T_CYAN "\x1b[36m"
#define T_GREY "\x1b[37m"
#define T_DIM "\x1b[90m"
#define T_RED "\x1b[91m"
#define T_WHITE "\x1b[97m"

static PrintConsole con;
static int bg3;
static uint8_t screen[256 * 192];      /* the bitmap as it should be, but for the map's dots */
#define VRAM8 ((uint8_t *)bgGetGfxPtr(bg3))

/* ---- drawing into `screen` ---- */
static void fill(int x, int y, int w, int h, uint8_t c)
{
    for (int j = y; j < y + h; j++) memset(&screen[j * 256 + x], c, (size_t)w);
}

static void box(int x, int y, int w, int h, uint8_t inside)   /* a panel with a lit top edge */
{
    fill(x, y, w, h, COL_EDGE);
    fill(x + 1, y, w - 2, 1, COL_EDGE_LIT);
    fill(x + 1, y + 1, w - 2, h - 2, inside);
}

static void send_rows(int y, int h)
{
    DC_FlushRange(&screen[y * 256], (uint32_t)h * 256);
    dmaCopyWords(3, &screen[y * 256], VRAM8 + y * 256, (uint32_t)h * 256);
}

static const uint8_t heart[6] = { 0x36, 0x7F, 0x7F, 0x3E, 0x1C, 0x08 };   /* 7 wide */
static void draw_heart(int x, int y)
{
    for (int j = 0; j < 6; j++)
        for (int i = 0; i < 7; i++)
            if (heart[j] & (0x40 >> i)) screen[(y + j) * 256 + x + i] = COL_HEART;
}

/* ---- the players' cards ---- */
static struct { int on, health, max, lives; } card_was[2];

static void draw_card(int k, const game_player_t *p, int playing)
{
    int x = k ? 129 : 2;
    box(x, CARD_Y, 125, CARD_H, COL_PANEL);
    int on = playing && p->present;
    if (on) {
        draw_heart(x + 92, CARD_Y + 8);
        /* health: a segment per 8 */
        int max = p->health_max > 0 ? p->health_max : 1, h = p->health < 0 ? 0 : p->health > max ? max : p->health;
        int bx = x + 8, by = CARD_Y + 24;
        fill(bx - 1, by - 1, BAR_W + 2, 9, COL_EDGE);
        fill(bx, by, BAR_W, 7, COL_BAR_BACK);
        int w = h * BAR_W / max;
        uint8_t c = h * 2 > max ? COL_BAR_GREEN : h * 4 > max ? COL_BAR_YELLOW : COL_BAR_RED;
        fill(bx, by, w, 7, c);
        fill(bx, by, w, 1, COL_EDGE_LIT);      /* (a highlight) */
        for (int u = 8; u < max; u += 8) fill(bx + u * BAR_W / max, by, 1, 7, COL_BAR_TICK);
    }
    send_rows(CARD_Y, CARD_H);
    card_was[k].on = on; card_was[k].health = p->health; card_was[k].max = p->health_max;
    card_was[k].lives = p->lives;
}

static void card_text(int k, const game_player_t *p, int playing, int demo)
{
    int col = k ? 17 : 1;
    if (playing && p->present)
        printf("\x1b[1;%dH%s%dP " T_WHITE "%07lu  " T_GREY "x%-2d", col, k ? T_CYAN : T_GOLD, k + 1,
               (unsigned long)p->score, p->lives < 0 ? 0 : p->lives);
    else if (k == 0 && demo)
        printf("\x1b[1;%dH" T_GOLD "1P " T_DIM "demo         ", col);
    else
        printf("\x1b[1;%dH" T_DIM "%dP             ", col, k + 1);
}

/* ---- the map ---- */
static uint8_t *cells;
#define CELLS_MAX (64 * 1024)
static game_map_t map;
static int have_map, map_stage = -1, map_retry;
static int zoom_whole;                 /* R: the whole stage, not filling the area */
static int zoom88;                     /* pixels per cell, 8.8 fixed */
static int ox, oy;                     /* the first cell shown */
static int dx0, dy0, mw, mh;           /* where in the area the map is drawn, and its size */
static uint8_t base[AREA_W * AREA_H];  /* the map, without the dots */
static int base_ok;                    /* 1: base is the map as shown, and on the screen; 2: empty */

static void set_zoom(void)
{
    int zx = (AREA_W << 8) / map.w, zy = (AREA_H << 8) / map.h;
    int fit = zx < zy ? zx : zy;                       /* the whole stage */
    int big = zx > zy ? zx : zy;                       /* filling the area one way, scrolling the other */
    if (big > 4 << 8) big = 4 << 8;
    zoom88 = zoom_whole || big < fit ? fit : big;
    mw = (map.w * zoom88) >> 8; if (mw > AREA_W) mw = AREA_W;
    mh = (map.h * zoom88) >> 8; if (mh > AREA_H) mh = AREA_H;
    dx0 = (AREA_W - mw) / 2;
    dy0 = (AREA_H - mh) / 2;
    base_ok = 0;
}

static void load_map(int stage)
{
    map_stage = stage;
    have_map = cells && game_level_map(&map, cells, CELLS_MAX);
    if (have_map) set_zoom();
    base_ok = 0;
}

/* Keep the cell (cx, cy) away from the edges of what's shown. */
static void follow(int cx, int cy)
{
    int vw = (mw << 8) / zoom88, vh = (mh << 8) / zoom88;   /* cells shown */
    int nx = ox, ny = oy;
    if (vw >= map.w) nx = 0;
    else {
        if (cx < nx + vw / 4 || cx > nx + vw * 3 / 4) nx = cx - vw / 2;
        if (nx < 0) nx = 0;
        if (nx > map.w - vw) nx = map.w - vw;
    }
    if (vh >= map.h) ny = 0;
    else {
        if (cy < ny + vh / 4 || cy > ny + vh * 3 / 4) ny = cy - vh / 2;
        if (ny < 0) ny = 0;
        if (ny > map.h - vh) ny = map.h - vh;
    }
    if (nx != ox || ny != oy) { ox = nx; oy = ny; base_ok = 0; }
}

static void draw_base(void)
{
    memset(base, COL_MAPBACK, sizeof base);
    base_ok = 1;
    int step = (1 << 24) / zoom88;      /* cells per pixel, 16.16 */
    for (int py = 0; py < mh; py++) {
        int cy = oy + (int)(((uint32_t)py * (uint32_t)step) >> 16);
        if (cy >= map.h) break;
        const uint8_t *row = &cells[cy * map.w];
        uint8_t *d = &base[(dy0 + py) * AREA_W + dx0];
        for (int px = 0; px < mw; px++) {
            int cx = ox + (int)(((uint32_t)px * (uint32_t)step) >> 16);
            if (cx >= map.w) break;
            uint8_t v = row[cx];
            d[px] = v == 0xFF ? COL_MAPBACK : game_col[v & 63];
        }
    }
}

/* The dots and the view's frame are sub-screen sprites, over the map and
 * kept inside it by a window: the hardware draws them, the map itself is
 * only sent when it changes. Sprite tiles: 0 a small dot, 1 a big one,
 * 2-5 a 32-pixel line across, 6-9 one down; a palette per kind of dot. */
enum { SPAL_P1 = 1, SPAL_P2, SPAL_ENEMY, SPAL_ITEM, SPAL_VIEW };
static int nspr;

static void spr(int x, int y, uint16_t shape, uint16_t size, int tile, int pal)
{
    if (nspr >= 128 || x < -32 || x >= 256 || y < -32 || y >= 192) return;
    volatile uint16_t *o = OAM_SUB + nspr++ * 4;
    o[0] = (uint16_t)((y & 0xFF) | shape | ATTR0_COLOR_16);
    o[1] = (uint16_t)((x & 0x1FF) | size << 14);
    o[2] = (uint16_t)(tile | ATTR2_PRIORITY(1) | ATTR2_PALETTE(pal));
}

static void dot(int x, int y, int big, int pal)   /* centred on (x, y) of the area */
{
    spr(AREA_X + x - 4, AREA_Y + y - 4, ATTR0_SQUARE, 0, big, pal);
}

static void frame_rect(int x0, int y0, int x1, int y1)
{
    for (int e = 0; e < 2; e++) {              /* across: top and bottom, 32 then 8 at a time */
        int y = AREA_Y + (e ? y1 : y0), x = x0;
        for (; x + 32 <= x1 + 1; x += 32) spr(AREA_X + x, y, ATTR0_WIDE, 1, 2, SPAL_VIEW);
        if (x <= x1) spr(AREA_X + x1 - 31, y, ATTR0_WIDE, 1, 2, SPAL_VIEW);
    }
    for (int e = 0; e < 2; e++) {              /* down: left and right */
        int x = AREA_X + (e ? x1 : x0), y = y0;
        for (; y + 32 <= y1 + 1; y += 32) spr(x, AREA_Y + y, ATTR0_TALL, 1, 6, SPAL_VIEW);
        if (y <= y1) spr(x, AREA_Y + y1 - 31, ATTR0_TALL, 1, 6, SPAL_VIEW);
    }
}

static void sprites_init(void)
{
    vramSetBankD(VRAM_D_SUB_SPRITE);
    uint32_t t[10][8];
    memset(t, 0, sizeof t);
    for (int r = 3; r <= 5; r++) t[0][r] = 0x00111000;          /* (a nibble a pixel, left in the low one) */
    t[1][2] = t[1][6] = 0x02222200;
    for (int r = 3; r <= 5; r++) t[1][r] = 0x02111200;
    for (int k = 2; k <= 5; k++) t[k][0] = 0x11111111;
    for (int k = 6; k <= 9; k++) for (int r = 0; r < 8; r++) t[k][r] = 0x00000001;
    memcpy((void *)SPRITE_GFX_SUB, t, sizeof t);
    static const uint16_t col[] = { 0, RGB15(31, 31, 31), RGB15(8, 31, 31), RGB15(31, 6, 6), RGB15(31, 28, 4), RGB15(10, 31, 10) };
    for (int p = 1; p <= SPAL_VIEW; p++) {
        SPRITE_PALETTE_SUB[p * 16 + 1] = col[p];
        SPRITE_PALETTE_SUB[p * 16 + 2] = RGB15(2, 2, 4);
    }
    for (int i = 0; i < 128; i++) OAM_SUB[i * 4] = ATTR0_DISABLED;
    /* the window: sprites only over the map */
    REG_WIN0H_SUB = (uint16_t)(AREA_X << 8 | (AREA_X + AREA_W));
    REG_WIN0V_SUB = (uint16_t)(AREA_Y << 8 | (AREA_Y + AREA_H));
    REG_WININ_SUB = 0x1F;                      /* inside: the backgrounds and the sprites */
    REG_WINOUT_SUB = 0x0F;                     /* outside: the backgrounds */
    REG_DISPCNT_SUB |= DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D | DISPLAY_WIN0_ON;
}

static void send_base(void)
{
    DC_FlushRange(base, sizeof base);
    for (int y = 0; y < AREA_H; y++)
        dmaCopyWords(3, &base[y * AREA_W], VRAM8 + (AREA_Y + y) * 256 + AREA_X, AREA_W);
}

/* world pixels to the area's */
static void to_area(int x, int y, int *sx, int *sy)
{
    *sx = dx0 + (((x - map.origin_x) - ox * 8) * zoom88 >> 11);
    *sy = dy0 + (((y - map.origin_y) - oy * 8) * zoom88 >> 11);
}

static void draw_map(const game_info_t *gi)
{
    int n_before = nspr;
    nspr = 0;
    if (!have_map) {
        if (base_ok != 2) { memset(base, COL_MAPBACK, sizeof base); send_base(); base_ok = 2; }
    } else {
        const game_player_t *p = gi->player[0].present ? &gi->player[0] : &gi->player[1];
        if (p->present && p->x) {
            int cx, cy;
            game_map_cell(&map, p->x, p->y, &cx, &cy);
            follow(cx, cy);
        }
        if (base_ok != 1) { draw_base(); send_base(); }
        /* (first in OAM is in front: the players, then the rest, then the frame) */
        for (int k = 0; k < 2; k++)
            if (gi->player[k].present && gi->player[k].x) {
                int sx, sy;
                to_area(gi->player[k].x, gi->player[k].y, &sx, &sy);
                dot(sx, sy, 1, k ? SPAL_P2 : SPAL_P1);
            }
        static game_object_t obj[80];
        int n = game_objects(obj, 80);
        for (int i = 0; i < n; i++) {
            const game_object_t *o = &obj[i];
            if (o->on_screen || o->hidden || (o->kind != GAME_OBJ_ENEMY && o->kind != GAME_OBJ_ITEM)) continue;
            int sx, sy;
            to_area(o->x, o->y, &sx, &sy);
            dot(sx, sy, 0, o->kind == GAME_OBJ_ENEMY ? SPAL_ENEMY : SPAL_ITEM);
        }
        /* the part the top screen shows */
        int x0, y0, x1, y1;
        to_area(gi->camera_x + video_view_x(), gi->camera_y + video_view_y(), &x0, &y0);
        to_area(gi->camera_x + video_view_x() + video_view_w() - 1,
                gi->camera_y + video_view_y() + video_view_h() - 1, &x1, &y1);
        frame_rect(x0, y0, x1, y1);
    }
    for (int i = nspr; i < n_before; i++) OAM_SUB[i * 4] = ATTR0_DISABLED;
}

/* ---- the status line ---- */
static void draw_status(const game_info_t *gi)
{
    static int last_vb, last_shown;
    static long last_frames;
    static int fps, gfps, arm7, halved;
    static uint32_t last_busy, last_half;
    if (vblank_count - last_vb >= 60) {
        int vb = vblank_count - last_vb;
        uint32_t busy = sound_arm7_busy();
        arm7 = (int)((busy - last_busy) / 3351u / (uint32_t)vb);   /* (bus clocks to 0.1 ms, a 60th) */
        last_busy = busy;
        halved = sound_arm7_half() != last_half;              /* (the ARM7 fell behind: half rate) */
        last_half = sound_arm7_half();
        fps = (frames_shown - last_shown) * 60 / vb;
        gfps = (int)(game_frames() - last_frames) * 60 / vb;
        last_vb = vblank_count; last_shown = frames_shown; last_frames = game_frames();
    }
    if (rewind_active()) {
        printf("\x1b[23;0H" T_RED " << REWIND  " T_GREY "%2d/%-2d              ", rewind_count(), rewind_capacity());
        return;
    }
    if (gi->playing) printf("\x1b[23;0H" T_GOLD "STG%-2d ", gi->stage);
    else printf("\x1b[23;0H      ");
    /* time per frame in ms (game, top screen, bottom screen) */
    int g = PROF_MS10(prof_avg[PROF_GAME]), v = PROF_MS10(prof_avg[PROF_VIDEO]), b = PROF_MS10(prof_avg[PROF_BOTTOM]);
    int sn = arm7;                      /* (the ARM7's synthesis: the ARM9's part is small) */
    if (sn > 9999) sn = 9999;
    if (g > 999) g = 999;
    if (v > 999) v = 999;
    if (b > 99) b = 99;
    /* frames a second, the game's/shown (fewer shown: frames skipped), and
     * times (30 characters: a 32nd on the last row would scroll the console) */
    printf(T_GREY "%2d/%-2d " T_DIM "g%2d v%2d.%d ", gfps, fps, g / 10, v / 10, v % 10);
    char sc = halved ? 'h' : 's';
    if (sn < 100) printf("%c%d.%d", sc, sn / 10, sn % 10);
    else printf("%c%3d", sc, sn / 10);               /* (whole ms from 10) */
    printf(" b%d.%d", b / 10, b % 10);
}

void bottom_message(const char *s)
{
    consoleSelect(&con);
    printf("\x1b[23;0H" T_GREY "%-31.31s", s);
}

/* ---- set up, and each frame ---- */
/* the mode the console runs this in (row 22, under the map): the DSi's gives
 * the ARM9 134 MHz (as its clock register reads back) and 16 MB */
void bottom_show_mode(void)
{
    consoleSelect(&con);
    if (!isDSiMode()) printf("\x1b[22;0H" T_GOLD "DS mode: 67 MHz, 4 MB (slower)");
    else if (REG_SCFG_CLK & 1) printf("\x1b[22;0H" T_DIM "DSi mode: 134 MHz, 16 MB");
    else printf("\x1b[22;0H" T_GOLD "DSi mode, 67 MHz (clock locked)");
}

void bottom_init(void)
{
    videoSetModeSub(MODE_5_2D);
    vramSetBankC(VRAM_C_SUB_BG);
    consoleInit(&con, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0, false, true);
    bg3 = bgInitSub(3, BgType_Bmp8, BgSize_B8_256x256, 4, 0);
    bgSetPriority(con.bgId, 0);
    bgSetPriority(bg3, 1);

    /* the game's colours: entries from 16 up, missing out 16k+15 */
    for (int c = 0, e = 16; c < 64; c++, e++) {
        if ((e & 15) == 15) e++;
        game_col[c] = (uint8_t)e;
    }
    BG_PALETTE_SUB[0] = RGB15(2, 2, 5);
    BG_PALETTE_SUB[COL_PANEL] = RGB15(4, 5, 10);
    BG_PALETTE_SUB[COL_EDGE] = RGB15(9, 11, 18);
    BG_PALETTE_SUB[COL_EDGE_LIT] = RGB15(18, 20, 27);
    BG_PALETTE_SUB[COL_MAPBACK] = RGB15(1, 1, 3);
    BG_PALETTE_SUB[COL_BAR_BACK] = RGB15(2, 2, 4);
    BG_PALETTE_SUB[COL_BAR_GREEN] = RGB15(6, 24, 8);
    BG_PALETTE_SUB[COL_BAR_YELLOW] = RGB15(28, 23, 4);
    BG_PALETTE_SUB[COL_BAR_RED] = RGB15(28, 6, 5);
    BG_PALETTE_SUB[COL_BAR_TICK] = RGB15(3, 4, 7);
    BG_PALETTE_SUB[COL_HEART] = RGB15(31, 9, 11);
    /* the text colours */
    BG_PALETTE_SUB[3 * 16 + 15] = RGB15(31, 26, 8);     /* gold */
    BG_PALETTE_SUB[6 * 16 + 15] = RGB15(12, 30, 31);    /* cyan */
    BG_PALETTE_SUB[7 * 16 + 15] = RGB15(22, 23, 26);    /* grey */
    BG_PALETTE_SUB[8 * 16 + 15] = RGB15(10, 11, 15);    /* dim */
    BG_PALETTE_SUB[9 * 16 + 15] = RGB15(31, 10, 10);    /* red */
    BG_PALETTE_SUB[15 * 16 + 15] = RGB15(31, 31, 31);   /* white */

    memset(screen, COL_BACK, sizeof screen);
    box(0, AREA_Y - 2, 256, AREA_H + 4, COL_MAPBACK);   /* the map's frame */
    send_rows(0, 192);
    game_player_t none = { 0 };
    draw_card(0, &none, 0);
    draw_card(1, &none, 0);
    sprites_init();
    cells = malloc(CELLS_MAX);
}

void bottom_update(void)
{
    static int tick, was_playing = -1;
    if (keys_down & KEY_R) { zoom_whole = !zoom_whole; if (have_map) set_zoom(); }
    game_info_t gi;
    game_info(&gi);
    /* a stage's map once it's being played (its stream is set up by then) */
    int key = gi.playing ? gi.stage : -1;
    if (key != map_stage) {
        if (key < 0) { map_stage = -1; have_map = 0; base_ok = 0; }
        else load_map(key);
        map_retry = 0;
    } else if (key >= 0 && !have_map && ++map_retry == 60) { load_map(key); map_retry = 0; }
    /* the game's colours, for the map */
    const uint16_t *pal = video_game_palette();
    for (int i = 0; i < 64; i++) BG_PALETTE_SUB[game_col[i]] = pal[i];

    consoleSelect(&con);
    tick++;
    if (tick & 1) draw_map(&gi);
    else {
        /* the cards' graphics when what they show changes; the text now and then */
        for (int k = 0; k < 2; k++) {
            const game_player_t *p = &gi.player[k];
            int on = gi.playing && p->present;
            if (on != card_was[k].on || (on && (p->health != card_was[k].health || p->health_max != card_was[k].max)))
                draw_card(k, p, gi.playing);
        }
        if ((tick & 15) == 0 || gi.playing != was_playing) {
            card_text(0, &gi.player[0], gi.playing, gi.demo);
            card_text(1, &gi.player[1], gi.playing, gi.demo);
            draw_status(&gi);
            was_playing = gi.playing;
        }
    }
}
