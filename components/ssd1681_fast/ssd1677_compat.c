#include "driver/gpio.h"
#include "ssd1681_fast.h"
#include "pad_bitmap.h"
#include "pad_bitmap_snes.h"
#include <stdio.h>
#include "status_font.h"

#include <stdlib.h>
#include <string.h>

#include "driver/spi_master.h"
#include "epaper_panel.h"
#include "epaper_panel_priv.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

/*
 * Safe Sticky compatibility backend.
 *
 * Two layouts share the panel:
 *  - Menu view: the whole 200x200 InkBoy canvas at 2x (400x400).
 *  - Game view: only the 160x144 Game Boy picture (canvas x 20..179,
 *    y 28..171) at 3x = 480x432, filling the full portrait width.
 * Switching layout forces one full refresh so no old pixels remain.
 *
 * InkBoy renders a 200x200 one-bit canvas. Sticky has a native 800x480
 * SSD1677 panel normally presented as a rotated 480x800 portrait canvas.
 * Each InkBoy pixel becomes a 2x2 block in a 400x400 region. The remaining
 * portrait space is used by the touchscreen controller.
 *
 * This backend deliberately uses the SSD1677's documented full and partial
 * refresh modes. It does not load InkBoy's SSD1681-specific fast waveform.
 */

enum {
    PIN_EPD_MOSI = 14,
    PIN_EPD_CLK = 13,
    PIN_EPD_MISO = 12,
    PIN_EPD_CS = 15,
    PIN_EPD_DC = 16,
    PIN_EPD_RST = 17,
    PIN_EPD_BUSY = 18,
    PIN_EPD_EN = 47,

    STICKY_NATIVE_WIDTH = 800,
    STICKY_NATIVE_HEIGHT = 480,
    STICKY_SCALE = 2,
    STICKY_GAME_SIZE = SSD1681_WIDTH * STICKY_SCALE,
    STICKY_GAME_X = 320,
    STICKY_GAME_Y = 40,
    STICKY_REGION_STRIDE = STICKY_GAME_SIZE / 8,
    STICKY_MENU_REGION_BYTES = STICKY_REGION_STRIDE * STICKY_GAME_SIZE,

    /* Game view: 160x144 at 3x, portrait top y = PLAY_TOP. */
    PLAY_SRC_X = 20,
    PLAY_SRC_Y = 28,
    PLAY_SRC_W = 160,
    PLAY_SRC_H = 144,
    PLAY_SCALE = 3,
    PLAY_TOP = 24,
    PLAY_PORTRAIT_H = PLAY_SRC_H * PLAY_SCALE,           /* 432 */
    PLAY_NATIVE_X = 799 - (PLAY_TOP + PLAY_PORTRAIT_H - 1), /* 344, byte aligned */
    PLAY_NATIVE_W = PLAY_PORTRAIT_H,                      /* 432 */
    PLAY_NATIVE_H = PLAY_SRC_W * PLAY_SCALE,              /* 480 */
    PLAY_REGION_STRIDE = PLAY_NATIVE_W / 8,
    PLAY_REGION_BYTES = PLAY_REGION_STRIDE * PLAY_NATIVE_H,
    STICKY_REGION_BYTES = PLAY_REGION_BYTES > STICKY_MENU_REGION_BYTES
                              ? PLAY_REGION_BYTES : STICKY_MENU_REGION_BYTES,
    STICKY_FULL_STRIDE = STICKY_NATIVE_WIDTH / 8,
    STICKY_FULL_BYTES = STICKY_FULL_STRIDE * STICKY_NATIVE_HEIGHT,
};

static const char *TAG = "sticky_display";

struct ssd1681_device {
    spi_device_handle_t spi;
    seeed_epaper_panel_handle_t panel;
    uint8_t logical[SSD1681_FRAME_BYTES];
    uint8_t *region;
    uint8_t *full;
    bool bus_created;
    bool powered;
    bool full_done;
    bool analog_on;
    bool drawn_game_view;
    bool direct_ready;      /* game view: panel prepared for partial, shown[] valid */
    uint8_t *native;        /* game area in the panel's own (mirrored) byte order */
    uint8_t *shown;         /* what the panel currently shows there */
    uint8_t *sub;           /* packed changed-box upload buffer */
    bool ram_synced;        /* controller "old" RAM (0x26) == "new" RAM (0x24) == shown */
    bool win_valid;         /* windowed upload: RAM state known (see direct_partial) */
    int prev_lo, prev_hi;   /* rows written by the last windowed update */
};

static volatile bool game_view;
/* Send only the rows that changed (saves SPI time). Off = always send the whole game area. */
static bool window_upload = true;
void ssd1681_set_window_upload(bool on) { window_upload = on; ESP_LOGI("rate", "EPD_WINDOW,%d", on); }

/* Trail fix: a pixel that just turned white is only light grey after one short
 * push. On the next update(s), while it stays white, tell the controller it
 * was black (old RAM) so it gets the wiggle + push again. 0 = off, 1 or 2
 * extra pushes. trail_black also re-pushes pixels that just turned black. */
static volatile unsigned trail_fix = 1;
static volatile bool trail_black;
static uint8_t *trail_p1, *trail_p2;   /* pixels owed 1 / 2 more pushes (panel byte order) */
static bool trail_clear = true;
void ssd1681_set_trail_fix(unsigned extra, bool black)
{
    trail_fix = extra > 2 ? 2 : extra; trail_black = black; trail_clear = true;
    ESP_LOGI("rate", "EPD_TRAIL_FIX,extra,%u,black,%d", trail_fix, black);
}

/* Smooth greys: the Game Boy's 4 shades as 3x3 halftone cells instead of the
 * 1-bit dithered canvas. shade_src = packed 2-bit image (160x144, 40 bytes/row,
 * leftmost pixel in the low bits, 0 = white .. 3 = black). */
enum { SHADE_ROW = 40, SHADE_BYTES = SHADE_ROW * 144 };
static const uint8_t *volatile shade_src;
static volatile bool halftone = true;    /* clustered greys inside each 3x3 pixel (chosen on glass); SETTINGS > PICTURE */
static uint8_t shade_seen[SHADE_BYTES];
/* Fine 4x4 ordered dither on the physical pixel grid (period 4 px instead of the
 * old 12 px): a dot is black when its rank < 0/5/11/16 for shades 0..3. */
static const uint8_t halftone_rank_fine[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
/* Clustered dots grow as one blob per 4x4 cell; e-ink renders blobs darker than lone dots. */
static const uint8_t halftone_rank_cluster[4][4] = {{12, 5, 6, 13}, {4, 0, 1, 7}, {11, 3, 2, 8}, {15, 10, 9, 14}};
static volatile bool halftone_cluster = true;
static uint8_t tone_threshold[4] = {0, 7, 13, 16};   /* black dots per 16 for shades 0..3 */

void ssd1681_set_tone(unsigned light, unsigned dark, int cluster)
{
    if (light <= 16) tone_threshold[1] = (uint8_t)light;
    if (dark <= 16) tone_threshold[2] = (uint8_t)dark;
    if (cluster >= 0) halftone_cluster = cluster != 0;
    memset(shade_seen, 0xff, sizeof shade_seen);   /* force a redraw */
}

void ssd1681_set_game_shades(const uint8_t *packed) { shade_src = packed; }

/* NES: 256x240 colour indices drawn at 1.5x (384x360) in the middle of the game
 * area, using the same halftone patterns as Game Boy greys. */
static const uint8_t *const volatile *nes_pic;
static const uint8_t *nes_shade;
static const volatile uint32_t *nes_count;
static uint32_t nes_seen = ~0u;
void ssd1681_set_nes_source(const uint8_t *const volatile *picture, const uint8_t *shade64,
                            const volatile uint32_t *counter)
{
    nes_shade = shade64; nes_count = counter; nes_seen = ~0u; nes_pic = picture;
}
void ssd1681_set_halftone(bool on) { halftone = on; }

/* ---- Papercade picture options (27 Oct 2026). Defaults keep the earlier look. ----
 * levels 17: NES/SNES pixels keep their own brightness (17 dot counts per 4x4 cell)
 *            instead of being rounded to 4 shades first.
 * smooth:    each panel pixel blends the 1-2 game pixels it covers (256 -> 480 and
 *            224 -> 420 are not whole steps, so nearest-pixel gives uneven columns).
 * settle:    when play goes idle, one deeper push before the panel powers down.
 * testcard:  grey steps, a ramp and fine lines in the game area, to judge on glass. */
static const uint8_t *nes_light;            /* 64 x 0..31, from the NES/SNES core */
static volatile unsigned pic_levels = 4;
static volatile bool pic_smooth;
static volatile unsigned settle_frames;
static volatile bool testcard, testcard_dirty;
static uint8_t lv_light = 12, lv_dark = 15;   /* 17-level darkness anchors (own pair; Game Boy keeps tone_threshold) */
void ssd1681_set_nes_lightness(const uint8_t *light64) { nes_light = light64; }
void ssd1681_set_levels(unsigned levels) { pic_levels = levels >= 17 ? 17 : 4; nes_seen = ~0u; ESP_LOGI("rate", "PIC_LEVELS,%u", pic_levels); }
void ssd1681_set_smooth(bool on) { pic_smooth = on; nes_seen = ~0u; ESP_LOGI("rate", "PIC_SMOOTH,%d", on); }
void ssd1681_set_settle(unsigned frames) { settle_frames = frames > 12 ? 12 : frames; ESP_LOGI("rate", "PIC_SETTLE,%u", settle_frames); }
void ssd1681_set_level_tone(unsigned light, unsigned dark)
{
    if (light <= 16) lv_light = (uint8_t)light;
    if (dark <= 16) lv_dark = (uint8_t)dark;
    nes_seen = ~0u;
    ESP_LOGI("rate", "PIC_LEVEL_TONE,%u,%u", lv_light, lv_dark);
}
void ssd1681_set_testcard(bool on) { testcard = on; testcard_dirty = true; nes_seen = ~0u; memset(shade_seen, 0xff, sizeof shade_seen); }

/* Darkness 0..255 for a brightness 0..31. It passes through today's 4 grey tones at the
 * middle of each old shade band (27.5 -> 0, 19.5 -> light, 11.5 -> dark, 3.5 -> black),
 * using its own light/dark pair (SETTINGS > NES AND SNES PICTURE > DARKNESS, rc ltone). */
static uint8_t dark_of_light(unsigned t)
{
    const int x[4] = {35, 115, 195, 275};                    /* band centres x10, dark to light */
    const int y[4] = {16 * 16, lv_dark * 16, lv_light * 16, 0};
    const int tx = (int)t * 10;
    int v;
    if (tx <= x[0]) v = y[0];
    else if (tx >= x[3]) v = y[3];
    else {
        int k = 0; while (tx > x[k + 1]) ++k;
        v = y[k] + (y[k + 1] - y[k]) * (tx - x[k]) / (x[k + 1] - x[k]);
    }
    v = v * 255 / 256;
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* A cell dot is black when darkness >= dot_thr[rank] (rank 0..15 from the 4x4 pattern). */
static uint8_t dot_thr[16];
static void build_dot_thr(void)
{
    for (unsigned r = 0; r < 16; ++r) dot_thr[r] = (uint8_t)((r * 255u + 128u) / 16u);
}

static bool shades_changed(void)
{
    if (testcard_dirty && game_view) return true;
    if (nes_pic && game_view) return nes_count && *nes_count != nes_seen;
    const uint8_t *src = shade_src;
    return src && halftone && game_view && memcmp(src, shade_seen, SHADE_BYTES) != 0;
}

void ssd1681_set_game_view(bool on)
{
    game_view = on;
    /* Games: custom fast waveform (level 4, ~20 ms). Menus: built-in waveform (level 2). */
    seeed_epaper_ssd1677_set_fast(on ? 4 : 2, 0);
    seeed_epaper_ssd1677_async_refresh(on);   /* games: build the next picture while the panel refreshes */
}

static inline bool logical_white(const uint8_t *frame, unsigned x, unsigned y)
{
    return (frame[y * (SSD1681_WIDTH / 8) + x / 8] &
            (uint8_t)(0x80u >> (x & 7u))) != 0;
}

static inline void region_pixel_stride(uint8_t *frame, unsigned stride,
                                      unsigned x, unsigned y, bool white)
{
    uint8_t *byte = &frame[y * stride + x / 8];
    const uint8_t mask = (uint8_t)(0x80u >> (x & 7u));
    if (white) *byte |= mask;
    else *byte &= (uint8_t)~mask;
}

static inline void region_pixel(uint8_t *frame, unsigned x, unsigned y, bool white)
{
    uint8_t *byte = &frame[y * STICKY_REGION_STRIDE + x / 8];
    const uint8_t mask = (uint8_t)(0x80u >> (x & 7u));
    if (white) *byte |= mask;
    else *byte &= (uint8_t)~mask;
}

static void portrait_pixel(uint8_t *frame, int x, int y, bool black)
{
    if (x < 0 || x >= 480 || y < 0 || y >= 800) return;
    const unsigned native_x = 799u - (unsigned)y;
    const unsigned native_y = (unsigned)x;
    uint8_t *byte = &frame[native_y * STICKY_FULL_STRIDE + native_x / 8];
    const uint8_t mask = (uint8_t)(0x80u >> (native_x & 7u));
    if (black) *byte &= (uint8_t)~mask;
    else *byte |= mask;
}

static void portrait_rect(uint8_t *frame, int x, int y, int width, int height,
                          bool black)
{
    for (int yy = y; yy < y + height; ++yy)
        for (int xx = x; xx < x + width; ++xx)
            portrait_pixel(frame, xx, yy, black);
}

/* Game Boy-style controller, pre-drawn by tools/make_pad_bitmap.py (pad_bitmap.h).
 * Centres shared with sticky_touch.c (portrait 480x800):
 *   D-pad (118, 598), B (300, 640), A (408, 575), SELECT (205, 725), START (325, 725).
 * The touch sensor does not respond near the bottom edge (y > ~770). */
/* The MENU pill (portrait y 457..482) only works in play; menus and the
 * ADD GAMES page put text there, so leave it out of them. */
static void (*picture_request)(void);   /* called when the panel starts refreshing a game picture */
void ssd1681_set_picture_request(void (*fn)(void)) { picture_request = fn; }

static bool pad_snes;   /* Super Nintendo layout: X/Y/A/B diamond plus L and R */
void ssd1681_set_pad_style(bool snes) { pad_snes = snes; }

static void draw_touch_controller(uint8_t *frame, bool play)
{
    const uint8_t (*pad)[PAD_W / 8] = (pad_snes && play) ? pad_bitmap_snes : pad_bitmap;   /* menus: always Game Boy style */
    for (int y = 0; y < PAD_H; ++y) {
        if (!play && PAD_Y0 + y >= 450 && PAD_Y0 + y <= 488) continue;
        for (int bx = 0; bx < PAD_W / 8; ++bx) {
            const uint8_t bits = pad[y][bx];
            if (!bits) continue;
            for (int k = 0; k < 8; ++k)
                if (bits & (0x80u >> k)) portrait_pixel(frame, bx * 8 + k, PAD_Y0 + y, true);
        }
    }
}


/* ---- Status line: battery (and game name in play) ------------------------
 * In play: a band along the bottom edge (portrait y 768..799, below the
 * controller, where touch does not work anyway). In menus: top-right corner.
 * Drawn with every full redraw; in play, a battery change also updates just
 * the band. Controller RAM x equals portrait y, RAM y equals portrait x. */
enum { BAND_Y0 = 768, BAND_H = 32, BAND_STRIDE = BAND_H / 8 };
typedef void (*status_px_fn)(void *ctx, int x, int y, bool black);
static volatile int batt_pct = -1;
static volatile bool batt_usb, batt_chg, batt_known;
static char status_title[40];
static uint8_t *band_shown, *band_new;

static volatile int batt_minutes = -1;
static volatile bool batt_to_full;
/* The time text is redrawn at most every 5 minutes (or when it appears/disappears),
 * so the status line does not refresh over and over while the estimate settles. */
void ssd1681_set_battery_time(int minutes, bool to_full)
{
    static int64_t last_change;
    const int64_t now = esp_timer_get_time();
    const bool appear = (minutes < 0) != (batt_minutes < 0) || to_full != batt_to_full;
    if (appear || now - last_change > 5 * 60 * 1000000LL) {
        if (minutes != batt_minutes || to_full != batt_to_full) last_change = now;
        batt_minutes = minutes; batt_to_full = to_full;
    }
}

void ssd1681_set_battery(int percent, bool usb, bool charging)
{
    batt_pct = percent; batt_usb = usb; batt_chg = charging; batt_known = true;
}

void ssd1681_set_status_title(const char *name)
{
    size_t n = 0;
    if (name) {
        while (name[n] && n < sizeof status_title - 1) {
            if (name[n] == '(' || (name[n] == '.' && (name[n + 1] == 'g' || name[n + 1] == 'G'))) break;
            status_title[n] = name[n]; ++n;
        }
        while (n && status_title[n - 1] == ' ') --n;
    }
    status_title[n] = 0;
}

static void full_px(void *ctx, int x, int y, bool black) { portrait_pixel((uint8_t *)ctx, x, y, black); }
static void band_px(void *ctx, int x, int y, bool black)
{
    if (x < 0 || x >= 480 || y < BAND_Y0 || y >= BAND_Y0 + BAND_H) return;
    uint8_t *b = (uint8_t *)ctx + x * BAND_STRIDE + (y - BAND_Y0) / 8;
    const uint8_t m = (uint8_t)(0x80u >> ((y - BAND_Y0) & 7));
    if (black) *b &= (uint8_t)~m; else *b |= m;
}

static int status_char_w(char c) { return (c < 32 || c > 126) ? 0 : status_font_w[c - 32]; }
static int status_text_w(const char *s) { int w = 0; while (*s) w += status_char_w(*s++); return w; }
static int status_text(status_px_fn f, void *ctx, int x, int y, const char *s, bool black)
{
    for (; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        const int g = *s - 32, w = status_font_w[g], stride = (w + 7) / 8;
        const uint8_t *bits = status_font_bits + status_font_off[g];
        for (int r = 0; r < STATUS_FONT_H; ++r)
            for (int c = 0; c < w; ++c)
                if (bits[r * stride + c / 8] & (0x80u >> (c & 7))) f(ctx, x + c, y + r, black);
        x += w;
    }
    return x;
}

/* Battery icon (30x14 + nub) and percentage, right-aligned at `right`.
 * Returns the left edge used. */
static int draw_battery(status_px_fn f, void *ctx, int right, int y)
{
    char text[48], left[32] = "";
    const int pct = batt_pct, mins = batt_minutes;
    const bool low = pct >= 0 && pct <= 15 && !batt_usb;
    /* "3h 20m  85%" on battery, "full in 40m  90%" while charging. */
    if (mins > 0 && (!batt_usb || (batt_chg && pct < 99))) {   /* (no "full in" for the last percent) */
        char t[16];
        const int m = mins > 99 * 60 ? 99 * 60 : mins;
        if (m >= 60) snprintf(t, sizeof t, "%dh %02dm", m / 60, m % 60);
        else snprintf(t, sizeof t, "%dm", m);
        snprintf(left, sizeof left, batt_usb ? "full in %s  " : "%s  ", t);
    }
    if (pct < 0) snprintf(text, sizeof text, "--%%");
    else snprintf(text, sizeof text, low ? "%sLOW %d%%" : "%s%d%%", left, pct);
    const int tw = status_text_w(text);
    /* Percentage first, then the icon at the right edge: "100% [battery]". */
    const int bw = 30, bh = 14, bx = right - 3 - bw, by = y + 2;
    status_text(f, ctx, bx - 8 - tw, y, text, true);
    for (int i = 0; i < bw; ++i) for (int t = 0; t < 2; ++t) { f(ctx, bx + i, by + t, true); f(ctx, bx + i, by + bh - 1 - t, true); }
    for (int j = 0; j < bh; ++j) for (int t = 0; t < 2; ++t) { f(ctx, bx + t, by + j, true); f(ctx, bx + bw - 1 - t, by + j, true); }
    for (int j = 4; j < bh - 4; ++j) for (int i = 0; i < 3; ++i) f(ctx, bx + bw + i, by + j, true);
    const int inner = bw - 6, fill = pct < 0 ? 0 : (inner * pct + 50) / 100;
    for (int j = 3; j < bh - 3; ++j) for (int i = 0; i < fill; ++i) f(ctx, bx + 3 + i, by + j, true);
    if (batt_usb) {
        /* Lightning bolt, drawn inverted over the fill so it shows on any level. */
        static const char *bolt[10] = {"....##", "...##.", "..##..", ".#####", "#####.",
                                       "..##..", ".##...", ".#....", "#.....", "......"};
        const int ox = bx + bw / 2 - 3, oy = by + 2;
        for (int r = 0; r < 10; ++r)
            for (int c = 0; bolt[r][c]; ++c)
                if (bolt[r][c] == '#') {
                    const int x = ox + c, yy = oy + r;
                    const bool filled = x < bx + 3 + fill && yy >= by + 3 && yy < by + bh - 3;
                    f(ctx, x, yy, !filled);
                }
    }
    return bx - 8 - tw;
}

static void draw_status(status_px_fn f, void *ctx, bool play)
{
    if (!play) { if (batt_known) draw_battery(f, ctx, 440, 30); return; }
    for (int x = 16; x < 464; ++x) f(ctx, x, BAND_Y0 + 3, true);
    const int left = batt_known ? draw_battery(f, ctx, 464, BAND_Y0 + 9) : 464;
    if (!status_title[0]) return;
    const int max_w = left - 16 - 16;
    if (status_text_w(status_title) <= max_w) { status_text(f, ctx, 16, BAND_Y0 + 9, status_title, true); return; }
    char cut[sizeof status_title + 3];
    size_t n = strlen(status_title);
    while (n) {
        memcpy(cut, status_title, n); strcpy(cut + n, "...");
        if (status_text_w(cut) <= max_w) break;
        --n;
    }
    if (n) status_text(f, ctx, 16, BAND_Y0 + 9, cut, true);
}

static bool band_alloc(void)
{
    if (!band_shown) band_shown = heap_caps_malloc(480 * BAND_STRIDE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!band_new) band_new = heap_caps_malloc(480 * BAND_STRIDE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return band_shown && band_new;
}

static void band_render(uint8_t *buf)
{
    memset(buf, 0xff, 480 * BAND_STRIDE);
    draw_status(band_px, buf, true);
}

/* In play: if the status line changed, update just that band, then make the
 * controller's old RAM match so later game updates leave it alone. */
static void band_update(struct ssd1681_device *d)
{
    if (!band_alloc()) return;
    band_render(band_new);
    if (!memcmp(band_new, band_shown, 480 * BAND_STRIDE)) return;
    seeed_epaper_panel_t *panel = (seeed_epaper_panel_t *)d->panel;
    const seeed_epaper_area_t io = {.x = BAND_Y0, .y = 0, .width = BAND_H, .height = 480};
    esp_err_t err = panel->driver->set_window(panel, &io);
    if (!err) err = panel->driver->write_image(panel, band_shown, 480 * BAND_STRIDE, true);
    if (!err) err = panel->driver->set_window(panel, &io);
    if (!err) err = panel->driver->write_image(panel, band_new, 480 * BAND_STRIDE, false);
    if (!err) err = panel->driver->set_window(panel, &io);
    if (!err) err = panel->driver->refresh(panel, SEEED_EPAPER_REFRESH_PARTIAL);
    if (!err) err = panel->driver->set_window(panel, &io);
    if (!err) err = panel->driver->write_image(panel, band_new, 480 * BAND_STRIDE, true);
    uint8_t *t = band_shown; band_shown = band_new; band_new = t;
    ESP_LOGI("rate", "STATUS_BAND,percent,%d,usb,%d,result,%s", batt_pct, batt_usb, esp_err_to_name(err));
}

static void build_play_native(struct ssd1681_device *d);
static uint8_t reverse8(uint8_t b)
{
    b = (uint8_t)((b & 0xf0) >> 4 | (b & 0x0f) << 4);
    b = (uint8_t)((b & 0xcc) >> 2 | (b & 0x33) << 2);
    return (uint8_t)((b & 0xaa) >> 1 | (b & 0x55) << 1);
}

static void build_play_region(struct ssd1681_device *d)
{
    if (((halftone && shade_src) || nes_pic) && d->native) {
        /* The library mirrors rows on upload, so hand it the un-mirrored image. */
        build_play_native(d);
        for (unsigned y = 0; y < PLAY_NATIVE_H; ++y)
            for (unsigned k = 0; k < PLAY_REGION_STRIDE; ++k)
                d->region[y * PLAY_REGION_STRIDE + k] =
                    reverse8(d->native[y * PLAY_REGION_STRIDE + PLAY_REGION_STRIDE - 1 - k]);
        return;
    }
    memset(d->region, 0xff, PLAY_REGION_BYTES);
    for (unsigned gy = 0; gy < PLAY_SRC_H; ++gy) {
        for (unsigned gx = 0; gx < PLAY_SRC_W; ++gx) {
            const bool white = logical_white(d->logical, PLAY_SRC_X + gx, PLAY_SRC_Y + gy);
            if (white) continue;
            /* portrait (gx*3+dx, PLAY_TOP+gy*3+dy) -> native (799-py, px) */
            const unsigned rx = PLAY_NATIVE_W - 1 - gy * PLAY_SCALE;
            const unsigned ry = gx * PLAY_SCALE;
            for (unsigned dy = 0; dy < PLAY_SCALE; ++dy)
                for (unsigned dx = 0; dx < PLAY_SCALE; ++dx)
                    region_pixel_stride(d->region, PLAY_REGION_STRIDE, rx - dy, ry + dx, false);
        }
    }
}

/* Game view straight into the panel's byte order (what the library's mirror_x
 * would produce from build_play_region), one logical column per 3 rows. */
static void build_testcard(struct ssd1681_device *d);
static bool build_nes_levels(struct ssd1681_device *d);
static void build_play_native(struct ssd1681_device *d)
{
    if (testcard) { build_testcard(d); return; }
    if (nes_pic && pic_levels == 17 && nes_light && build_nes_levels(d)) return;
    if (nes_pic) {
        /* Full width: 256 -> 480 (x1.875). The 8 overscan lines at the top and
         * bottom are dropped, 224 lines -> 420, centred in the 432-tall area.
         * Step 1 reads the picture in order (fast) into a small transposed 2-bit
         * copy in internal RAM; step 2 writes each panel row from one column. */
        enum { NW = 256, NY0 = 8, NH = 224, OUT_H = 420, Y_OFF = (PLAY_NATIVE_W - OUT_H) / 2, TS = NH / 4 };
        static uint8_t *cols;                      /* [256][56] : 224 shades, 2 bits each */
        static uint8_t ny_of[PLAY_NATIVE_W];      /* panel column -> NES line (255 = border) */
        static uint8_t nx_of[PLAY_NATIVE_H];      /* panel row -> NES column */
        if (!cols) {
            cols = heap_caps_malloc(NW * TS, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (!cols) cols = heap_caps_malloc(NW * TS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            for (unsigned c = 0; c < PLAY_NATIVE_W; ++c)
                ny_of[c] = (c < Y_OFF || c >= Y_OFF + OUT_H) ? 255 : (uint8_t)((c - Y_OFF) * NH / OUT_H);
            for (unsigned r = 0; r < PLAY_NATIVE_H; ++r) nx_of[r] = (uint8_t)(r * NW / PLAY_NATIVE_H);
        }
        const uint8_t *pic = *nes_pic;
        nes_seen = nes_count ? *nes_count : 0;
        if (!cols || !pic) { memset(d->native, 0xff, PLAY_REGION_BYTES); return; }
        memset(cols, 0, NW * TS);
        for (unsigned y = 0; y < NH; ++y) {
            const uint8_t *line = pic + (NY0 + y) * NW;
            const unsigned byte = y >> 2, shift = (y & 3) * 2;
            for (unsigned x = 0; x < NW; ++x) cols[x * TS + byte] |= (uint8_t)(nes_shade[line[x] & 63] << shift);
        }
        const uint8_t (*rank)[4] = halftone_cluster ? halftone_rank_cluster : halftone_rank_fine;
        for (unsigned r = 0; r < PLAY_NATIVE_H; ++r) {           /* r = portrait x 0..479 */
            uint8_t *row = d->native + (size_t)r * PLAY_REGION_STRIDE;
            memset(row, 0xff, PLAY_REGION_STRIDE);
            const uint8_t *col = cols + nx_of[r] * TS;
            const uint8_t *rk = rank[r & 3];
            for (unsigned c = Y_OFF; c < Y_OFF + OUT_H; ++c) {   /* c = portrait y */
                const unsigned ny = ny_of[c];
                const unsigned sh = (col[ny >> 2] >> ((ny & 3) * 2)) & 3;
                if (sh && rk[c & 3] < tone_threshold[sh]) row[c >> 3] &= (uint8_t)~(0x80u >> (c & 7u));
            }
        }
        return;
    }
    const uint8_t *src = halftone ? shade_src : NULL;
    if (src) {
        memcpy(shade_seen, src, SHADE_BYTES);
        const uint8_t *threshold = tone_threshold;
        const uint8_t (*halftone_rank)[4] = halftone_cluster ? halftone_rank_cluster : halftone_rank_fine;
        for (unsigned gx = 0; gx < PLAY_SRC_W; ++gx) {
            for (unsigned dx = 0; dx < PLAY_SCALE; ++dx) {
                uint8_t *row = d->native + ((size_t)gx * PLAY_SCALE + dx) * PLAY_REGION_STRIDE;
                memset(row, 0xff, PLAY_REGION_STRIDE);
                for (unsigned gy = 0; gy < PLAY_SRC_H; ++gy) {
                    const unsigned shade = (shade_seen[gy * SHADE_ROW + gx / 4] >> ((gx & 3) * 2)) & 3;
                    if (!shade) continue;
                    for (unsigned dy = 0; dy < PLAY_SCALE; ++dy) {
                        const unsigned c = gy * PLAY_SCALE + dy;
                        const unsigned r = gx * PLAY_SCALE + dx;
                        if (halftone_rank[r & 3][c & 3] >= threshold[shade]) continue;
                        row[c >> 3] &= (uint8_t)~(0x80u >> (c & 7u));
                    }
                }
            }
        }
        return;
    }
    for (unsigned gx = 0; gx < PLAY_SRC_W; ++gx) {
        uint8_t *row = d->native + (size_t)gx * PLAY_SCALE * PLAY_REGION_STRIDE;
        memset(row, 0xff, PLAY_REGION_STRIDE);
        for (unsigned gy = 0; gy < PLAY_SRC_H; ++gy) {
            if (logical_white(d->logical, PLAY_SRC_X + gx, PLAY_SRC_Y + gy)) continue;
            for (unsigned dy = 0; dy < PLAY_SCALE; ++dy) {
                const unsigned c = gy * PLAY_SCALE + dy;
                row[c >> 3] &= (uint8_t)~(0x80u >> (c & 7u));
            }
        }
        for (unsigned dx = 1; dx < PLAY_SCALE; ++dx)
            memcpy(row + dx * PLAY_REGION_STRIDE, row, PLAY_REGION_STRIDE);
    }
}

/* NES/SNES with 17 grey levels. The picture is read in bands of 16 game columns
 * (16+1 x 224 bytes, about 3.8 KB, so reads stay in order and the working copy is small),
 * and every panel pixel takes the darkness of the game pixel under it, or with smooth on,
 * the area-weighted blend of the 1-2 game pixels it covers in each direction. */
static bool build_nes_levels(struct ssd1681_device *d)
{
    enum { NW = 256, NY0 = 8, NH = 224, OUT_H = 420, Y_OFF = (PLAY_NATIVE_W - OUT_H) / 2, BW = 16 };
    static uint8_t *band;                              /* [BW + 1][NH] darkness 0..255 */
    static uint8_t col_a[PLAY_NATIVE_H], col_w[PLAY_NATIVE_H];   /* panel row -> game column, blend weight */
    static uint8_t line_a[PLAY_NATIVE_W], line_w[PLAY_NATIVE_W];   /* panel column -> game line, blend weight */
    static bool tables_smooth = true, tables_ready;
    if (!band) {
        band = heap_caps_malloc((BW + 1) * NH, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!band) band = heap_caps_malloc((BW + 1) * NH, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!band) return false;
        build_dot_thr();
    }
    const bool smooth = pic_smooth;
    if (!tables_ready || tables_smooth != smooth) {
        /* Coverage of panel pixel i is [i*src/out, (i+1)*src/out) in Q8 game pixels. */
        for (unsigned r = 0; r < PLAY_NATIVE_H; ++r) {
            const unsigned x0 = r * NW * 256u / PLAY_NATIVE_H, x1 = (r + 1) * NW * 256u / PLAY_NATIVE_H;
            unsigned a = x0 >> 8, w = 0;
            if (smooth && ((x1 - 1) >> 8) != a && a + 1 < NW) w = (x1 - ((a + 1) << 8)) * 255u / (x1 - x0);
            if (!smooth) a = (r * NW / PLAY_NATIVE_H);
            col_a[r] = (uint8_t)a; col_w[r] = (uint8_t)w;
        }
        for (unsigned c = 0; c < PLAY_NATIVE_W; ++c) {
            if (c < Y_OFF || c >= Y_OFF + OUT_H) { line_a[c] = 255; line_w[c] = 0; continue; }
            const unsigned i = c - Y_OFF;
            const unsigned y0 = i * NH * 256u / OUT_H, y1 = (i + 1) * NH * 256u / OUT_H;
            unsigned a = y0 >> 8, w = 0;
            if (smooth && ((y1 - 1) >> 8) != a && a + 1 < NH) w = (y1 - ((a + 1) << 8)) * 255u / (y1 - y0);
            if (!smooth) a = i * NH / OUT_H;
            line_a[c] = (uint8_t)a; line_w[c] = (uint8_t)w;
        }
        tables_smooth = smooth; tables_ready = true;
    }
    const uint8_t *pic = *nes_pic;
    nes_seen = nes_count ? *nes_count : 0;
    if (!pic) { memset(d->native, 0xff, PLAY_REGION_BYTES); return true; }
    uint8_t dark[64];
    for (unsigned i = 0; i < 64; ++i) dark[i] = dark_of_light(nes_light[i] > 31 ? 31 : nes_light[i]);
    const uint8_t (*rank)[4] = halftone_cluster ? halftone_rank_cluster : halftone_rank_fine;
    int band_x0 = -1;
    for (unsigned r = 0; r < PLAY_NATIVE_H; ++r) {          /* r = portrait x 0..479 */
        const unsigned a = col_a[r], w = col_w[r];
        if (band_x0 < 0 || a < (unsigned)band_x0 || a >= (unsigned)band_x0 + BW) {
            band_x0 = (int)(a & ~(BW - 1u));
            const unsigned n = (unsigned)band_x0 + BW + 1 <= NW ? BW + 1 : NW - (unsigned)band_x0;
            for (unsigned y = 0; y < NH; ++y) {
                const uint8_t *line = pic + (NY0 + y) * NW + band_x0;
                for (unsigned j = 0; j < n; ++j) band[j * NH + y] = dark[line[j] & 63];
            }
        }
        const uint8_t *ca = band + (a - (unsigned)band_x0) * NH;
        const uint8_t *cb = (w && a + 1 < NW) ? ca + NH : ca;
        uint8_t *row = d->native + (size_t)r * PLAY_REGION_STRIDE;
        memset(row, 0xff, PLAY_REGION_STRIDE);
        const uint8_t *rk = rank[r & 3];
        for (unsigned c = Y_OFF; c < Y_OFF + OUT_H; ++c) {   /* c = portrait y */
            const unsigned ly = line_a[c], wy = line_w[c];
            unsigned v = ca[ly];
            if (w) v = (v * (255u - w) + cb[ly] * w) / 255u;
            if (wy) {
                const unsigned ly1 = ly + 1 < NH ? ly + 1 : ly;
                unsigned v2 = ca[ly1];
                if (w) v2 = (v2 * (255u - w) + cb[ly1] * w) / 255u;
                v = (v * (255u - wy) + v2 * wy) / 255u;
            }
            if (v && v >= dot_thr[rk[c & 3]]) row[c >> 3] &= (uint8_t)~(0x80u >> (c & 7u));
        }
    }
    return true;
}

/* Test card (rc testcard 1). Portrait layout, 480 wide (r) x 432 tall (c):
 *   c   8..135  17 steps, 0..16 black dots per 4x4 cell (left = white)
 *   c 144..199  smooth ramp, white to black
 *   c 208..263  today's 4 Game Boy tones (white, light, dark, black)
 *   c 272..327  1-px, 2-px, 3-px and 4-px black lines, 4 px apart
 *   c 336..423  1-px and 2-px checkerboards and a solid black block */
static void build_testcard(struct ssd1681_device *d)
{
    testcard_dirty = false;
    build_dot_thr();
    const uint8_t (*rank)[4] = halftone_cluster ? halftone_rank_cluster : halftone_rank_fine;
    for (unsigned r = 0; r < PLAY_NATIVE_H; ++r) {
        uint8_t *row = d->native + (size_t)r * PLAY_REGION_STRIDE;
        memset(row, 0xff, PLAY_REGION_STRIDE);
        const uint8_t *rk = rank[r & 3];
        for (unsigned c = 0; c < PLAY_NATIVE_W; ++c) {
            bool black = false;
            if (c >= 8 && c < 136) {
                const unsigned step = r * 17 / PLAY_NATIVE_H;           /* 0..16 */
                const bool gap = (r * 17 % PLAY_NATIVE_H) < 17 * 2;     /* thin white gap between steps */
                black = !gap && rk[c & 3] < step;
            } else if (c >= 144 && c < 200) {
                black = r * 255u / (PLAY_NATIVE_H - 1) >= dot_thr[rk[c & 3]] && r;
            } else if (c >= 208 && c < 264) {
                const unsigned k = r * 4 / PLAY_NATIVE_H;               /* 0..3 */
                const unsigned tones[4] = {0, tone_threshold[1], tone_threshold[2], 16};
                black = rk[c & 3] < tones[k];
            } else if (c >= 272 && c < 328) {
                const unsigned k = r * 4 / PLAY_NATIVE_H, wdt = k + 1, period = wdt + 4;
                black = ((r % 120) % period) < wdt;
            } else if (c >= 336 && c < 424) {
                const unsigned k = r * 3 / PLAY_NATIVE_H;
                if (k == 0) black = ((r ^ c) & 1) != 0;
                else if (k == 1) black = (((r >> 1) ^ (c >> 1)) & 1) != 0;
                else black = true;
            }
            if (black) row[c >> 3] &= (uint8_t)~(0x80u >> (c & 7u));
        }
    }
}

/* Upload only the box that changed. The controller compares its "old" RAM
 * (0x26) with its "new" RAM (0x24); after every update both are set to the new
 * picture so that, outside the box, old == new and nothing is driven. */
static esp_err_t upload_box(seeed_epaper_panel_t *panel, const seeed_epaper_area_t *io,
                           const uint8_t *data, size_t len, bool old_plane)
{
    esp_err_t err = panel->driver->set_window(panel, io);
    if (!err) err = panel->driver->write_image(panel, data, len, old_plane);
    return err;
}

/* Full game area every update: old picture to RAM 0x26, new to 0x24, then run.
 * (A changed-box variant that kept 0x26 synced after each update left ghost
 *  copies on the real panel, so the controller must not work that way.) */
static esp_err_t direct_partial(struct ssd1681_device *d)
{
    seeed_epaper_panel_t *panel = (seeed_epaper_panel_t *)d->panel;
    const int64_t t_scan = esp_timer_get_time();
    const size_t S = PLAY_REGION_STRIDE;
    if (trail_fix && !trail_p1) {
        trail_p1 = heap_caps_calloc(1, PLAY_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        trail_p2 = heap_caps_calloc(1, PLAY_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    const bool tf = trail_fix && trail_p1 && trail_p2 && d->sub && window_upload && d->win_valid;
    if (trail_p1 && (!tf || trail_clear)) {
        memset(trail_p1, 0, PLAY_REGION_BYTES); memset(trail_p2, 0, PLAY_REGION_BYTES);
        trail_clear = false;
    }
    /* Rows (panel order) that differ between what is shown and what is wanted,
     * and rows that only need a trail-fix push. */
    int lo = -1, hi = -1, tlo = -1, thi = -1;
    for (int r = 0; r < (int)PLAY_NATIVE_H; ++r) {
        const uint8_t *n = d->native + (size_t)r * S, *o = d->shown + (size_t)r * S;
        if (memcmp(n, o, S)) { if (lo < 0) lo = r; hi = r; }
        if (!tf) continue;
        uint8_t *sub = d->sub + (size_t)r * S;
        const uint8_t *p1 = trail_p1 + (size_t)r * S, *p2 = trail_p2 + (size_t)r * S;
        uint8_t any = 0;
        for (size_t i = 0; i < S; ++i) {
            const uint8_t force = (uint8_t)((p1[i] | p2[i]) & ~(n[i] ^ o[i]));
            sub[i] = o[i] ^ force;   /* old RAM says "the other colour" -> driven again */
            any |= force;
        }
        if (any) { if (tlo < 0) tlo = r; thi = r; }
    }
    int ulo = lo, uhi = hi;
    if (tlo >= 0) { if (ulo < 0 || tlo < ulo) ulo = tlo; if (thi > uhi) uhi = thi; }
    if (ulo < 0) return ESP_OK;
    /* Windowed upload. The controller has no plane copy, so after an update its
     * old RAM (0x26) still holds the picture before that update in the rows that
     * changed. Writing the union of this update's rows and the previous update's
     * rows keeps old == new everywhere outside the window, so nothing outside it
     * is driven. Without a known RAM state, send everything once. */
    int wlo = 0, whi = (int)PLAY_NATIVE_H - 1;
    if (window_upload && d->win_valid) {
        wlo = ulo; whi = uhi;
        if (d->prev_lo >= 0) { if (d->prev_lo < wlo) wlo = d->prev_lo; if (d->prev_hi > whi) whi = d->prev_hi; }
    }
    const size_t off = (size_t)wlo * S, len = (size_t)(whi - wlo + 1) * S;
    const seeed_epaper_area_t io = {.x = STICKY_NATIVE_WIDTH - PLAY_NATIVE_X - PLAY_NATIVE_W, .y = (uint16_t)wlo,
                                    .width = PLAY_NATIVE_W, .height = (uint16_t)(whi - wlo + 1)};
    esp_err_t err = panel->driver->set_window(panel, &io);
    if (!err) err = panel->driver->write_image(panel, (tf ? d->sub : d->shown) + off, len, true);
    if (!err) err = panel->driver->set_window(panel, &io);
    if (!err) err = panel->driver->write_image(panel, d->native + off, len, false);
    const int64_t up_done = esp_timer_get_time();
    if (!err) err = panel->driver->set_window(panel, &io);
    /* The picture is in the panel: the emulator can draw the next one while it refreshes. */
    if (picture_request) picture_request();
    if (!err) err = panel->driver->refresh(panel, SEEED_EPAPER_REFRESH_PARTIAL);
    {   static unsigned n; static int64_t s; s += up_done - t_scan; if (++n == 50) { ESP_LOGI("rate", "UPDATE_UPLOAD,ms,%lld,rows,%d", (long long)(s / n / 1000), whi - wlo + 1); n = 0; s = 0; } }
    if (err == ESP_OK) {
        /* Full send: every row's old RAM now holds the previous picture, so treat all as changed once. */
        if (!window_upload || !d->win_valid) { d->prev_lo = 0; d->prev_hi = (int)PLAY_NATIVE_H - 1; }
        else { d->prev_lo = ulo; d->prev_hi = uhi; }
        /* Pixels that changed now owe trail_fix more pushes; older debts move down. */
        if (tf || (trail_fix && trail_p1 && window_upload && !d->win_valid)) {
            const bool two = trail_fix >= 2, blk = trail_black;
            for (size_t i = 0; i < PLAY_REGION_BYTES; ++i) {
                const uint8_t diff = d->native[i] ^ d->shown[i];
                const uint8_t fresh = (uint8_t)(diff & (blk ? 0xff : d->native[i]));   /* bit 1 = white */
                if (two) { trail_p1[i] = (uint8_t)(trail_p2[i] & ~diff); trail_p2[i] = fresh; }
                else { trail_p1[i] = fresh; }
            }
        }
        d->win_valid = true;
        static unsigned n, extra; static uint64_t rows;
        rows += (unsigned)(whi - wlo + 1);
        if (lo < 0) ++extra;
        if (++n == 100) {
            ESP_LOGI("rate", "EPD_WINDOW_ROWS,avg,%u,of,%u,trail_only_updates,%u",
                     (unsigned)(rows / n), (unsigned)PLAY_NATIVE_H, extra);
            n = 0; rows = 0; extra = 0;
        }
    } else d->win_valid = false;
    return err;
}

/* Full-resolution picture over the menu canvas (covers, sleep screen). Borrowed:
 * the bits stay valid until cleared with NULL. 1 = black, MSB first, rows of w bits,
 * placed at (x, y) in the 400x400 menu area. */
static const uint8_t *volatile ov_bits;
static unsigned ov_w, ov_h, ov_x, ov_y;
void ssd1681_set_overlay(const uint8_t *bits, unsigned w, unsigned h, unsigned x, unsigned y)
{
    ov_w = w; ov_h = h; ov_x = x; ov_y = y; ov_bits = bits;
}

/* Sharp menu text: a 400x400 layer flipped over the scaled canvas (see screen_draw.c). */
static const uint8_t *volatile text_layer;
void ssd1681_set_text_layer(const uint8_t *bits) { text_layer = bits; }

/* True when the text layer differs from what the last menu refresh showed. */
static bool text_layer_changed(void)
{
    static uint8_t *seen;
    const uint8_t *tl = text_layer;
    if (!tl) return false;
    if (!seen) seen = heap_caps_calloc(1, STICKY_GAME_SIZE * (STICKY_GAME_SIZE / 8), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!seen) return true;
    if (!memcmp(seen, tl, STICKY_GAME_SIZE * (STICKY_GAME_SIZE / 8))) return false;
    memcpy(seen, tl, STICKY_GAME_SIZE * (STICKY_GAME_SIZE / 8));
    return true;
}

static void build_region(struct ssd1681_device *d)
{
    memset(d->region, 0xff, STICKY_REGION_BYTES);
    for (unsigned y = 0; y < SSD1681_HEIGHT; ++y) {
        for (unsigned x = 0; x < SSD1681_WIDTH; ++x) {
            const bool white = logical_white(d->logical, x, y);
            const unsigned rx = STICKY_GAME_SIZE - 1 - y * STICKY_SCALE;
            const unsigned ry = x * STICKY_SCALE;
            for (unsigned dy = 0; dy < STICKY_SCALE; ++dy)
                for (unsigned dx = 0; dx < STICKY_SCALE; ++dx)
                    region_pixel(d->region, rx - dx, ry + dy, white);
        }
    }
    const uint8_t *tl = text_layer;
    if (tl) {
        for (unsigned Y = 0; Y < STICKY_GAME_SIZE; ++Y) {
            const uint8_t *row = tl + Y * (STICKY_GAME_SIZE / 8);
            for (unsigned b = 0; b < STICKY_GAME_SIZE / 8; ++b) {
                if (!row[b]) continue;
                for (unsigned k = 0; k < 8; ++k) if (row[b] & (0x80u >> k)) {
                    const unsigned X = b * 8 + k;
                    uint8_t *byte = &d->region[X * STICKY_REGION_STRIDE + (STICKY_GAME_SIZE - 1 - Y) / 8];
                    *byte ^= (uint8_t)(0x80u >> ((STICKY_GAME_SIZE - 1 - Y) & 7u));
                }
            }
        }
    }
    const uint8_t *ov = ov_bits;
    if (ov) {
        const unsigned stride = (ov_w + 7) / 8;
        for (unsigned j = 0; j < ov_h && ov_y + j < STICKY_GAME_SIZE; ++j)
            for (unsigned i = 0; i < ov_w && ov_x + i < STICKY_GAME_SIZE; ++i)
                if (ov[j * stride + i / 8] & (0x80u >> (i & 7)))
                    region_pixel(d->region, STICKY_GAME_SIZE - 1 - (ov_y + j), ov_x + i, false);
    }
}

/* One summary line every 5 s (tag "rate", always on): screen updates per second. */
static void rate_note(int64_t now, int64_t elapsed_us)
{
    static int64_t window_start;
    static unsigned count;
    static int64_t sum;
    if (!window_start) window_start = now;
    ++count; sum += elapsed_us;
    if (now - window_start >= 5000000) {
        ESP_LOGI("rate", "DISPLAY_RATE,updates_per_s_x10,%u,avg_ms,%u,view,%s",
                 (unsigned)(count * 10000000LL / (now - window_start)),
                 (unsigned)(sum / count / 1000), game_view ? "game" : "menu");
        window_start = now; count = 0; sum = 0;
    }
}

/* Quick menus: a menu change is drawn with the game's short waveform (~0.1 s instead of
 * ~0.55 s), and every pixel it drives is remembered in `touched`. Once the menu has been
 * still for a moment, ssd1681_menu_clean() redraws all touched pixels with the panel's
 * own waveform, wiping the faint ghosting the short waveform leaves. */
static bool quick_menus = true;
static uint8_t *clean_base;     /* last picture drawn; also the panel's picture */
static uint8_t *touched;        /* every pixel a quick update drove since the last clean pass */
static bool clean_pending, clean_valid;
static int64_t last_quick_us;
void ssd1681_set_quick_menus(bool on) { quick_menus = on; }

static esp_err_t refresh_target(struct ssd1681_device *d, bool full,
                                ssd1681_timing_t *timing)
{
    const int64_t started = esp_timer_get_time();
    const bool play = game_view;
    /* A layout change must repaint everything, including the old area. */
    if (play != d->drawn_game_view || !d->full_done) full = true;
    if (play && !full && d->direct_ready && d->native && d->shown && d->sub) {
        /* Fast path: our own buffers, straight to the controller. */
        build_play_native(d);
        const int64_t built = esp_timer_get_time();
        esp_err_t err = direct_partial(d);
        {   /* where an update's time goes: picture build, upload+refresh (every 50th) */
            static unsigned n; static int64_t sb, su;
            sb += built - started; su += esp_timer_get_time() - built;
            if (++n == 50) { ESP_LOGI("rate", "UPDATE_SPLIT,build_ms,%lld,upload_refresh_ms,%lld", (long long)(sb / n / 1000), (long long)(su / n / 1000)); n = 0; sb = su = 0; }
        }
        if (err == ESP_OK) {
            uint8_t *t = d->shown; d->shown = d->native; d->native = t;
            band_update(d);
        } else { d->direct_ready = false; d->win_valid = false; }
        timing->activation_us = esp_timer_get_time() - started;
        timing->busy_us = timing->activation_us;
        rate_note(esp_timer_get_time(), timing->activation_us);
        ESP_LOGI(TAG, "refresh mode=partial view=game direct=1 elapsed=%lldms result=%s",
                 (long long)(timing->activation_us / 1000), esp_err_to_name(err));
        return err;
    }
    if (play) build_play_region(d);
    else build_region(d);
    esp_err_t err;
    if (full) {
        memset(d->full, 0xff, STICKY_FULL_BYTES);
        if (play) {
            for (unsigned y = 0; y < PLAY_NATIVE_H; ++y)
                memcpy(d->full + y * STICKY_FULL_STRIDE + PLAY_NATIVE_X / 8,
                       d->region + y * PLAY_REGION_STRIDE, PLAY_REGION_STRIDE);
        } else {
            for (unsigned y = 0; y < STICKY_GAME_SIZE; ++y) {
                memcpy(d->full + (STICKY_GAME_Y + y) * STICKY_FULL_STRIDE +
                           STICKY_GAME_X / 8,
                       d->region + y * STICKY_REGION_STRIDE,
                       STICKY_REGION_STRIDE);
            }
        }
        draw_touch_controller(d->full, play);
        draw_status(full_px, d->full, play);
        if (play && band_alloc()) band_render(band_shown);   /* what the full redraw shows */
        const seeed_epaper_area_t area = {
            .x = 0, .y = 0,
            .width = STICKY_NATIVE_WIDTH, .height = STICKY_NATIVE_HEIGHT,
        };
        err = seeed_epaper_panel_refresh_area(
            d->panel, &area, d->full, STICKY_FULL_STRIDE,
            SEEED_EPAPER_PIXEL_FORMAT_MONO1_MSB, SEEED_EPAPER_REFRESH_FULL);
        if (err == ESP_OK) { d->full_done = true; d->drawn_game_view = play; }
    } else if (play) {
        const seeed_epaper_area_t area = {
            .x = PLAY_NATIVE_X, .y = 0,
            .width = PLAY_NATIVE_W, .height = PLAY_NATIVE_H,
        };
        err = seeed_epaper_panel_refresh_area(
            d->panel, &area, d->region, PLAY_REGION_STRIDE,
            SEEED_EPAPER_PIXEL_FORMAT_MONO1_MSB, SEEED_EPAPER_REFRESH_PARTIAL);
        if (picture_request) picture_request();
    } else {
        const seeed_epaper_area_t area = {
            .x = STICKY_GAME_X, .y = STICKY_GAME_Y,
            .width = STICKY_GAME_SIZE, .height = STICKY_GAME_SIZE,
        };
        if (quick_menus && !touched) touched = heap_caps_calloc(1, STICKY_MENU_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        const bool quick = quick_menus && clean_valid && touched;
        if (quick)   /* remember what this update drives (picture before vs after) */
            for (size_t i = 0; i < STICKY_MENU_REGION_BYTES; ++i) touched[i] |= (uint8_t)(clean_base[i] ^ d->region[i]);
        seeed_epaper_ssd1677_menu_wave(quick);
        err = seeed_epaper_panel_refresh_area(
            d->panel, &area, d->region, STICKY_REGION_STRIDE,
            SEEED_EPAPER_PIXEL_FORMAT_MONO1_MSB, SEEED_EPAPER_REFRESH_PARTIAL);
        if (err == ESP_OK && quick) {
            memcpy(clean_base, d->region, STICKY_MENU_REGION_BYTES);
            clean_pending = true; last_quick_us = esp_timer_get_time();
        } else if (err == ESP_OK && clean_base) {
            memcpy(clean_base, d->region, STICKY_MENU_REGION_BYTES);
            if (touched) memset(touched, 0, STICKY_MENU_REGION_BYTES);
            clean_pending = false;
        } else if (err != ESP_OK) clean_valid = false;
    }
    if (err == ESP_OK && full && !play) {   /* a full redraw is the cleanest reference */
        if (!clean_base) clean_base = heap_caps_malloc(STICKY_MENU_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (clean_base) { memcpy(clean_base, d->region, STICKY_MENU_REGION_BYTES); clean_valid = true; clean_pending = false; }
        if (touched) memset(touched, 0, STICKY_MENU_REGION_BYTES);
    }
    if (play) { clean_valid = false; clean_pending = false; }
    if (err == ESP_OK && play && d->native && d->shown) {
        build_play_native(d);
        memcpy(d->shown, d->native, PLAY_REGION_BYTES);
        d->direct_ready = !full;      /* a partial through the library prepared the panel */
        d->ram_synced = false;        /* the library left old/new RAM different */
        d->win_valid = false;         /* ...so the next direct update sends everything */
    } else d->direct_ready = false;
    timing->activation_us = esp_timer_get_time() - started;
    timing->busy_us = timing->activation_us;
    ESP_LOGI(TAG, "refresh mode=%s view=%s elapsed=%lldms result=%s",
             full ? "full" : "partial", play ? "game" : "menu",
             (long long)(timing->activation_us / 1000),
             esp_err_to_name(err));
    return err;
}

bool ssd1681_menu_needs_clean(ssd1681_handle_t d)
{
    return d && !game_view && clean_pending && clean_valid && clean_base && touched &&
           esp_timer_get_time() - last_quick_us > 600000;   /* before the panel powers down at 0.75 s */
}

esp_err_t ssd1681_menu_clean(ssd1681_handle_t d)
{
    if (!ssd1681_menu_needs_clean(d) || !d->full_done || d->drawn_game_view) return ESP_OK;
    const int64_t started = esp_timer_get_time();
    const seeed_epaper_area_t area = {
        .x = STICKY_GAME_X, .y = STICKY_GAME_Y,
        .width = STICKY_GAME_SIZE, .height = STICKY_GAME_SIZE,
    };
    /* 1) Put "current with every touched pixel flipped" in the panel's new RAM (no update),
     * 2) then update to current: the built-in waveform fully redraws every pixel any quick
     *    update drove, including ones that changed and changed back. */
    for (size_t i = 0; i < STICKY_MENU_REGION_BYTES; ++i) touched[i] ^= d->region[i];   /* = flipped picture */
    esp_err_t err = seeed_epaper_panel_write_bitmap(d->panel, &area, touched, STICKY_REGION_STRIDE,
                                                    SEEED_EPAPER_PIXEL_FORMAT_MONO1_MSB, SEEED_EPAPER_REFRESH_PARTIAL);
    memset(touched, 0, STICKY_MENU_REGION_BYTES);
    if (err == ESP_OK) {
        seeed_epaper_ssd1677_menu_wave(false);
        err = seeed_epaper_panel_refresh_area(d->panel, &area, d->region, STICKY_REGION_STRIDE,
                                              SEEED_EPAPER_PIXEL_FORMAT_MONO1_MSB, SEEED_EPAPER_REFRESH_PARTIAL);
    }
    if (err == ESP_OK) memcpy(clean_base, d->region, STICKY_MENU_REGION_BYTES);
    else clean_valid = false;   /* next menu change goes the slow, safe way */
    clean_pending = false;
    ESP_LOGI(TAG, "MENU_CLEAN,us,%lld,result,%s", (long long)(esp_timer_get_time() - started), esp_err_to_name(err));
    return err;
}

static esp_err_t apply_masks(struct ssd1681_device *d, const uint8_t *black,
                             const uint8_t *white, const uint8_t *special,
                             bool *changed)
{
    *changed = false;
    for (size_t i = 0; i < SSD1681_FRAME_BYTES; ++i) {
        if ((black[i] & white[i]) ||
            (special && ((black[i] | white[i]) & special[i])))
            return ESP_ERR_INVALID_ARG;
        const uint8_t before = d->logical[i];
        d->logical[i] &= (uint8_t)~black[i];
        d->logical[i] |= white[i];
        if (special) d->logical[i] &= (uint8_t)~special[i];
        *changed |= before != d->logical[i];
    }
    return ESP_OK;
}

esp_err_t ssd1681_create(ssd1681_handle_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    struct ssd1681_device *d = calloc(1, sizeof(*d));
    if (!d) return ESP_ERR_NO_MEM;
    d->region = heap_caps_malloc(STICKY_REGION_BYTES,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    d->full = heap_caps_malloc(STICKY_FULL_BYTES,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    d->native = heap_caps_malloc(PLAY_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    d->shown = heap_caps_malloc(PLAY_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    d->sub = heap_caps_malloc(PLAY_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!d->region || !d->full) {
        ssd1681_destroy(d);
        return ESP_ERR_NO_MEM;
    }
    memset(d->logical, 0xff, sizeof(d->logical));

    /* The memory card shares this bus (CS = GPIO8). Keep it deselected, or an
     * inserted card listens to screen traffic and fights over MISO. */
    {
        const gpio_config_t sd_cs = {.pin_bit_mask = 1ULL << 8, .mode = GPIO_MODE_OUTPUT,
                                     .pull_up_en = GPIO_PULLUP_ENABLE};
        gpio_config(&sd_cs);
        gpio_set_level(8, 1);
    }
    spi_bus_config_t bus = {
        .mosi_io_num = PIN_EPD_MOSI,
        .miso_io_num = PIN_EPD_MISO,
        .sclk_io_num = PIN_EPD_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = STICKY_FULL_BYTES,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) goto fail;
    d->bus_created = err == ESP_OK;

    spi_device_interface_config_t device = {
        .clock_speed_hz = 20 * 1000 * 1000,   /* SSD1677 write limit; halves upload time */
        .mode = 0,
        .spics_io_num = PIN_EPD_CS,
        .queue_size = 1,
    };
    err = spi_bus_add_device(SPI2_HOST, &device, &d->spi);
    if (err != ESP_OK) goto fail;

    seeed_epaper_panel_config_t config = {
        .spi_handle = d->spi,
        .pin_dc = PIN_EPD_DC,
        .pin_rst = PIN_EPD_RST,
        .pin_busy = PIN_EPD_BUSY,
        .pin_enable = PIN_EPD_EN,
        .busy_timeout_ms = 20000,
        .reset_low_ms = 10,
        .reset_high_ms = 10,
        .busy_level = 1,
        .enable_level = 1,
        .mirror_x = true,
    };
    err = seeed_epaper_new_panel(SEEED_EPAPER_PANEL_SSD1677, &config, &d->panel);
    if (err != ESP_OK) goto fail;
    /* Use the Sticky copy of the SSD1677 driver (adds the speed levels). */
    {
        extern const seeed_epaper_driver_t *seeed_epaper_ssd1677_sticky_driver(void);
        ((seeed_epaper_panel_t *)d->panel)->driver = seeed_epaper_ssd1677_sticky_driver();
    }
    *out = d;
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "create failed: %s", esp_err_to_name(err));
    ssd1681_destroy(d);
    return err;
}

esp_err_t ssd1681_enable_continuous_play(ssd1681_handle_t d)
{
    return d ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t ssd1681_power_on(ssd1681_handle_t d)
{
    if (!d || !d->panel) return ESP_ERR_INVALID_ARG;
    d->powered = true;
    return ESP_OK;
}

esp_err_t ssd1681_write_frame(ssd1681_handle_t d, const uint8_t *frame,
                              size_t length, bool previous, int64_t *upload_us)
{
    (void)previous;
    if (!d || !frame || length != SSD1681_FRAME_BYTES || !upload_us)
        return ESP_ERR_INVALID_ARG;
    const int64_t started = esp_timer_get_time();
    memcpy(d->logical, frame, length);
    *upload_us = esp_timer_get_time() - started;
    return ESP_OK;
}

esp_err_t ssd1681_analog_power(ssd1681_handle_t d, bool on,
                               ssd1681_timing_t *timing)
{
    if (!d || !timing) return ESP_ERR_INVALID_ARG;
    *timing = (ssd1681_timing_t){0};
    d->analog_on = on;
    if (!on && d->panel && settle_frames && game_view && d->direct_ready && d->shown && d->sub &&
        seeed_epaper_ssd1677_deep_push((int)settle_frames)) {
        /* Sharpen when still: tell the panel every pixel is the opposite colour (old RAM =
         * inverse of the picture) so each one gets one more push toward what it shows. */
        seeed_epaper_panel_t *panel = (seeed_epaper_panel_t *)d->panel;
        const int64_t t0 = esp_timer_get_time();
        for (size_t i = 0; i < PLAY_REGION_BYTES; ++i) d->sub[i] = (uint8_t)~d->shown[i];
        const seeed_epaper_area_t io = {.x = STICKY_NATIVE_WIDTH - PLAY_NATIVE_X - PLAY_NATIVE_W, .y = 0,
                                        .width = PLAY_NATIVE_W, .height = PLAY_NATIVE_H};
        esp_err_t err = panel->driver->set_window(panel, &io);
        if (!err) err = panel->driver->write_image(panel, d->sub, PLAY_REGION_BYTES, true);
        if (!err) err = panel->driver->set_window(panel, &io);
        if (!err) err = panel->driver->write_image(panel, d->shown, PLAY_REGION_BYTES, false);
        if (!err) err = panel->driver->set_window(panel, &io);
        if (!err) err = panel->driver->refresh(panel, SEEED_EPAPER_REFRESH_PARTIAL);
        seeed_epaper_ssd1677_deep_push_done();
        d->win_valid = false;   /* old RAM now holds the inverse: the next update sends everything */
        ESP_LOGI("rate", "PIC_SETTLED,frames,%u,ms,%lld,result,%s", settle_frames,
                 (long long)((esp_timer_get_time() - t0) / 1000), esp_err_to_name(err));
    }
    if (!on && d->panel) {
        extern esp_err_t seeed_epaper_ssd1677_sticky_idle(seeed_epaper_panel_t *panel);
        return seeed_epaper_ssd1677_sticky_idle((seeed_epaper_panel_t *)d->panel);
    }
    return ESP_OK;
}

esp_err_t ssd1681_vendor_full(ssd1681_handle_t d, const uint8_t *frame,
                              size_t length, ssd1681_timing_t *timing)
{
    if (!d || !frame || !timing || length != SSD1681_FRAME_BYTES)
        return ESP_ERR_INVALID_ARG;
    memcpy(d->logical, frame, length);
    return refresh_target(d, true, timing);
}

esp_err_t ssd1681_vendor_enable_mixed(ssd1681_handle_t d)
{
    return d && d->full_done ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t ssd1681_vendor_set_mixed_frames(ssd1681_handle_t d, unsigned frames)
{
    return d && (frames == 1 || frames == 2 || frames == 4)
               ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t ssd1681_vendor_set_fast_transport(ssd1681_handle_t d, bool enabled)
{
    (void)enabled;
    return d ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t ssd1681_vendor_gray_frame_rate(ssd1681_handle_t d, unsigned code)
{
    return d && code <= 7 ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t ssd1681_vendor_gray_strength(ssd1681_handle_t d, unsigned preset)
{
    return d && preset <= 3 ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t ssd1681_vendor_gray_wave_mode(ssd1681_handle_t d, unsigned mode)
{
    return d && mode < SSD1681_GRAY_WAVE_COUNT ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t ssd1681_vendor_mixed_resume(ssd1681_handle_t d,
                                      ssd1681_timing_t *timing)
{
    if (!d || !timing) return ESP_ERR_INVALID_ARG;
    *timing = (ssd1681_timing_t){0};
    d->analog_on = true;
    return ESP_OK;
}

esp_err_t ssd1681_vendor_mixed_scan(ssd1681_handle_t d,
                                    const uint8_t *black,
                                    const uint8_t *white, size_t length,
                                    ssd1681_timing_t *timing)
{
    if (!d || !black || !white || !timing || length != SSD1681_FRAME_BYTES)
        return ESP_ERR_INVALID_ARG;
    *timing = (ssd1681_timing_t){0};
    bool changed;
    ESP_RETURN_ON_ERROR(apply_masks(d, black, white, NULL, &changed),
                        TAG, "invalid drive masks");
    const bool text_changed = !game_view && text_layer_changed();
    if (!changed && !text_changed && !shades_changed()) return ESP_OK;
    d->analog_on = true;
    return refresh_target(d, false, timing);
}

esp_err_t ssd1681_vendor_gray_wave_scan(ssd1681_handle_t d,
                                        const uint8_t *black,
                                        const uint8_t *white,
                                        const uint8_t *special, size_t length,
                                        ssd1681_timing_t *timing)
{
    if (!d || !black || !white || !special || !timing ||
        length != SSD1681_FRAME_BYTES)
        return ESP_ERR_INVALID_ARG;
    *timing = (ssd1681_timing_t){0};
    bool changed;
    ESP_RETURN_ON_ERROR(apply_masks(d, black, white, special, &changed),
                        TAG, "invalid gray masks");
    if (!changed && !shades_changed()) return ESP_OK;
    d->analog_on = true;
    return refresh_target(d, false, timing);
}

esp_err_t ssd1681_power_off(ssd1681_handle_t d)
{
    if (!d) return ESP_ERR_INVALID_ARG;
    esp_err_t result = ESP_OK;
    if (d->panel && d->powered) result = seeed_epaper_panel_sleep(d->panel);
    d->powered = false;
    d->analog_on = false;
    return result;
}

esp_err_t ssd1681_destroy(ssd1681_handle_t d)
{
    if (!d) return ESP_OK;
    esp_err_t result = ssd1681_power_off(d);
    if (d->panel) {
        esp_err_t err = seeed_epaper_panel_del(d->panel);
        if (result == ESP_OK) result = err;
    }
    if (d->spi) {
        esp_err_t err = spi_bus_remove_device(d->spi);
        if (result == ESP_OK) result = err;
    }
    if (d->bus_created) {
        /* The memory card may still be on the bus; then the bus simply stays up. */
        esp_err_t err = spi_bus_free(SPI2_HOST);
        if (err != ESP_ERR_INVALID_STATE && result == ESP_OK) result = err;
    }
    heap_caps_free(d->native);
    heap_caps_free(d->shown);
    heap_caps_free(d->sub);
    heap_caps_free(d->region);
    heap_caps_free(d->full);
    free(d);
    return result;
}
