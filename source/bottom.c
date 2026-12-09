/*
 * The bottom screen: the stage's map and a HUD.
 *
 * The map (game_level_map) is the whole stage, a cell per 8x8 tile in the
 * tile's main colour, with the players, enemies and items as dots and the
 * part the top screen shows as a frame. R zooms: the whole stage, then 2x
 * and 4x following the player. Set pieces and the screens that aren't
 * stages have no map.
 *
 * Sub engine, mode 5: BG3 an 8-bit bitmap (the map; colour n + 1 is the
 * game's colour n, so it stays in step with the game's palette), BG0 the
 * text console (the HUD) over it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsi.h"

#define HUD_H 24                       /* the text rows at the top */
#define AREA_H (192 - HUD_H)           /* the map's */
#define COL_EMPTY 0
#define COL_P1 240
#define COL_P2 241
#define COL_ENEMY 242
#define COL_ITEM 243
#define COL_VIEW 244

static PrintConsole con;
static int bg3;
static uint8_t *cells;
#define CELLS_MAX (64 * 1024)
static game_map_t map;
static int have_map, map_stage = -1, map_retry;
static int zoom_level;                 /* 0 whole stage, 1 2x, 2 4x */
static int zoom88;                     /* pixels per cell, 8.8 fixed */
static int ox, oy;                     /* the first cell shown */
static int dx0, dy0, mw, mh;           /* where the map is drawn, and its size, in pixels */
static uint8_t base[256 * AREA_H];     /* the map, without the dots */
static int base_ok;                    /* 1: base is the map as shown, and on the screen */

void bottom_message(const char *s)
{
    consoleSelect(&con);
    printf("\x1b[2;0H%-32.32s", s);
}

void bottom_init(void)
{
    videoSetModeSub(MODE_5_2D);
    vramSetBankC(VRAM_C_SUB_BG);
    consoleInit(&con, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0, false, true);
    bg3 = bgInitSub(3, BgType_Bmp8, BgSize_B8_256x256, 4, 0);
    bgSetPriority(con.bgId, 0);
    bgSetPriority(bg3, 1);
    memset(bgGetGfxPtr(bg3), 0, 256 * 192);
    BG_PALETTE_SUB[COL_EMPTY] = RGB15(2, 2, 4);
    BG_PALETTE_SUB[COL_P1] = RGB15(31, 31, 31);
    BG_PALETTE_SUB[COL_P2] = RGB15(8, 31, 31);
    BG_PALETTE_SUB[COL_ENEMY] = RGB15(31, 4, 4);
    BG_PALETTE_SUB[COL_ITEM] = RGB15(31, 28, 4);
    BG_PALETTE_SUB[COL_VIEW] = RGB15(8, 31, 8);
    cells = malloc(CELLS_MAX);
}

/* ---- the map ---- */
static void set_zoom(void)
{
    /* the whole stage: the most that fits */
    int zx = (256 << 8) / map.w, zy = (AREA_H << 8) / map.h;
    int fit = zx < zy ? zx : zy;
    zoom88 = fit << zoom_level;
    mw = (map.w * zoom88) >> 8; if (mw > 256) mw = 256;
    mh = (map.h * zoom88) >> 8; if (mh > AREA_H) mh = AREA_H;
    dx0 = (256 - mw) / 2;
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
        if (cx < nx + vw / 4) nx = cx - vw / 2;
        if (cx > nx + vw * 3 / 4) nx = cx - vw / 2;
        if (nx < 0) nx = 0;
        if (nx > map.w - vw) nx = map.w - vw;
    }
    if (vh >= map.h) ny = 0;
    else {
        if (cy < ny + vh / 4) ny = cy - vh / 2;
        if (cy > ny + vh * 3 / 4) ny = cy - vh / 2;
        if (ny < 0) ny = 0;
        if (ny > map.h - vh) ny = map.h - vh;
    }
    if (nx != ox || ny != oy) { ox = nx; oy = ny; base_ok = 0; }
}

static void draw_base(void)
{
    memset(base, COL_EMPTY, sizeof base);
    base_ok = 1;
    int step = (1 << 24) / zoom88;      /* cells per pixel, 16.16 */
    for (int py = 0; py < mh; py++) {
        int cy = oy + (int)(((uint32_t)py * (uint32_t)step) >> 16);
        if (cy >= map.h) break;
        const uint8_t *row = &cells[cy * map.w];
        uint8_t *d = &base[(dy0 + py) * 256 + dx0];
        for (int px = 0; px < mw; px++) {
            int cx = ox + (int)(((uint32_t)px * (uint32_t)step) >> 16);
            if (cx >= map.w) break;
            uint8_t v = row[cx];
            d[px] = v == 0xFF ? COL_EMPTY : (uint8_t)(v + 1);
        }
    }
}

/* world pixels to the screen's */
static void to_screen(int x, int y, int *sx, int *sy)
{
    *sx = dx0 + (((x - map.origin_x) - ox * 8) * zoom88 >> 11);
    *sy = dy0 + (((y - map.origin_y) - oy * 8) * zoom88 >> 11);
}

/* The dots and the frame go straight into VRAM (16 bits at a time: VRAM
 * takes no byte writes), and come off again by putting back the map's pixels
 * under them, so the map itself is only sent when it changes. */
#define MAX_DRAWN 4096
static uint16_t drawn[MAX_DRAWN];      /* y * 256 + x of the area */
static int ndrawn;

static void put(int i, uint8_t c)
{
    volatile uint16_t *v = (volatile uint16_t *)((uint8_t *)bgGetGfxPtr(bg3) + HUD_H * 256) + (i >> 1);
    *v = (i & 1) ? (uint16_t)((*v & 0x00FF) | c << 8) : (uint16_t)((*v & 0xFF00) | c);
}

static void dot(int x, int y, int r, uint8_t c)
{
    for (int j = y - r; j <= y + r; j++)
        for (int i = x - r; i <= x + r; i++)
            if (i >= dx0 && i < dx0 + mw && j >= dy0 && j < dy0 + mh && ndrawn < MAX_DRAWN) {
                put(j * 256 + i, c);
                drawn[ndrawn++] = (uint16_t)(j * 256 + i);
            }
}

static void frame_rect(int x0, int y0, int x1, int y1, uint8_t c)
{
    for (int x = x0; x <= x1; x++) { dot(x, y0, 0, c); dot(x, y1, 0, c); }
    for (int y = y0 + 1; y < y1; y++) { dot(x0, y, 0, c); dot(x1, y, 0, c); }
}

static void send_base(void)
{
    DC_FlushRange(base, sizeof base);
    dmaCopyWords(3, base, (uint8_t *)bgGetGfxPtr(bg3) + HUD_H * 256, sizeof base);
    ndrawn = 0;
}

static void draw_map(const game_info_t *gi)
{
    if (!have_map) {
        if (base_ok != 2) { memset(base, COL_EMPTY, sizeof base); send_base(); base_ok = 2; }
        return;
    }
    const game_player_t *p = gi->player[0].present ? &gi->player[0] : &gi->player[1];
    if (p->present && p->x) {
        int cx, cy;
        game_map_cell(&map, p->x, p->y, &cx, &cy);
        follow(cx, cy);
    }
    if (base_ok != 1) { draw_base(); send_base(); }
    else {
        while (ndrawn) { int i = drawn[--ndrawn]; put(i, base[i]); }
    }
    /* the part the top screen shows */
    int x0, y0, x1, y1;
    to_screen(gi->camera_x + video_view_x(), gi->camera_y + video_view_y(), &x0, &y0);
    to_screen(gi->camera_x + video_view_x() + 255, gi->camera_y + video_view_y() + 191, &x1, &y1);
    frame_rect(x0, y0, x1, y1, COL_VIEW);
    static game_object_t obj[80];
    int n = game_objects(obj, 80);
    for (int i = 0; i < n; i++) {
        const game_object_t *o = &obj[i];
        if (o->on_screen || o->hidden) continue;
        int sx, sy;
        to_screen(o->x, o->y, &sx, &sy);
        if (o->kind == GAME_OBJ_ENEMY) dot(sx, sy, 1, COL_ENEMY);
        else if (o->kind == GAME_OBJ_ITEM) dot(sx, sy, 1, COL_ITEM);
    }
    for (int k = 1; k >= 0; k--)
        if (gi->player[k].present && gi->player[k].x) {
            int sx, sy;
            to_screen(gi->player[k].x, gi->player[k].y, &sx, &sy);
            dot(sx, sy, 2, k ? COL_P2 : COL_P1);
        }
}

/* ---- the HUD ---- */
static void draw_hud(const game_info_t *gi)
{
    static int last_vb, last_shown;
    static long last_frames;
    static int fps, gfps;
    if (vblank_count - last_vb >= 60) {
        int vb = vblank_count - last_vb;
        fps = (frames_shown - last_shown) * 60 / vb;
        gfps = (int)(game_frames() - last_frames) * 60 / vb;
        last_vb = vblank_count; last_shown = frames_shown; last_frames = game_frames();
    }
    consoleSelect(&con);
    for (int k = 0; k < 2; k++) {
        const game_player_t *p = &gi->player[k];
        if (gi->playing && p->present)
            printf("\x1b[%d;0H%dP %07lu  x%-2d  HP %2d/%-2d     ", k, k + 1, (unsigned long)p->score,
                   p->lives < 0 ? 0 : p->lives, p->health, p->health_max);
        else if (k == 0)
            printf("\x1b[0;0H%-32s", gi->demo ? "(demo)" : "");
        else
            printf("\x1b[1;0H%-32s", "");
    }
    char s[40];
    if (rewind_active()) snprintf(s, sizeof s, "<< rewind %d/%d", rewind_count(), rewind_capacity());
    else snprintf(s, sizeof s, "stage %-2d  %2d fps (game %2d)", gi->stage, fps, gfps);
    bottom_message(s);
    /* time per frame, microseconds: the game, building the top screen, the bottom, waiting */
    printf("\x1b[23;0Hg%5lu v%4lu b%4lu w%5lu   ", (unsigned long)(prof_avg[PROF_GAME] * 10 / 335),
           (unsigned long)(prof_avg[PROF_VIDEO] * 10 / 335), (unsigned long)(prof_avg[PROF_BOTTOM] * 10 / 335),
           (unsigned long)(prof_avg[PROF_WAIT] * 10 / 335));
}

void bottom_update(void)
{
    static int tick;
    if (keys_down & KEY_R) { zoom_level = (zoom_level + 1) % 3; if (have_map) set_zoom(); }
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
    for (int i = 0; i < 64; i++) BG_PALETTE_SUB[1 + i] = pal[i];
    tick++;
    if (tick & 1) draw_map(&gi);
    else if ((tick & 15) == 0) draw_hud(&gi);
}
