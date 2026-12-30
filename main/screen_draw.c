#include "screen_draw.h"
#include <string.h>
#include <stdio.h>
#include "gray_motion.h"
#include "menu_font.h"
#include "ssd1681_fast.h"
#include "esp_heap_caps.h"

/* Sharp menus: text is drawn at the screen's real resolution into a 400x400
 * layer that the display flips over the (2x) menu canvas, so it is black on
 * white and white inside highlight bars. Game-time text keeps the small glyphs. */
enum { HI = 400, HI_STRIDE = HI / 8 };
static uint8_t *hires;
static bool hires_on = true;

static void hires_clear(void)
{
    if (!hires) {
        hires = heap_caps_calloc(1, HI * HI_STRIDE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (hires) ssd1681_set_text_layer(hires);
    } else memset(hires, 0, HI * HI_STRIDE);
}

const uint8_t *screen_draw_text_layer(void) { return hires; }

static void frame_clear(uint8_t *frame, uint8_t value)
{
    memset(frame, value, SSD1681_FRAME_BYTES);
    hires_clear();
}

static const menu_font_t *font_for(unsigned scale) { return scale >= 2 ? &menu_font_large : &menu_font_small; }

static unsigned glyph_w(const menu_font_t *f, char c) { return (c < 32 || c > 126) ? f->w['-' - 32] : f->w[c - 32]; }

static unsigned hires_width(const char *text, unsigned scale)
{
    const menu_font_t *f = font_for(scale);
    unsigned w = 0;
    for (; *text; ++text) w += glyph_w(f, *text);
    return w;
}

/* Vertical placement: centre the capitals where the old 7-row glyph was. */
static int cap_center(const menu_font_t *f)
{
    static int cached[2] = {-1, -1};
    const int k = f == &menu_font_large;
    if (cached[k] < 0) {
        const int g = 'H' - 32, stride = (f->w[g] + 7) / 8;
        int top = -1, bottom = 0;
        for (int r = 0; r < f->h; ++r) {
            bool ink = false;
            for (int b = 0; b < stride; ++b) if (f->bits[f->off[g] + r * stride + b]) ink = true;
            if (ink) { if (top < 0) top = r; bottom = r; }
        }
        cached[k] = top < 0 ? f->h / 2 : (top + bottom) / 2;
    }
    return cached[k];
}

static void hires_text(int x, int y_canvas, const char *text, unsigned scale)
{
    const menu_font_t *f = font_for(scale);
    const int y0 = 2 * y_canvas + 7 * (int)scale - cap_center(f);
    for (; *text; ++text) {
        const char c = (*text < 32 || *text > 126) ? '-' : *text;
        const int g = c - 32, w = f->w[g], stride = (w + 7) / 8;
        const uint8_t *bits = f->bits + f->off[g];
        for (int r = 0; r < f->h; ++r) {
            const int Y = y0 + r;
            if (Y < 0 || Y >= HI) continue;
            for (int i = 0; i < w; ++i) {
                const int X = x + i;
                if (X < 0 || X >= HI) continue;
                if (bits[r * stride + i / 8] & (0x80u >> (i & 7))) hires[Y * HI_STRIDE + X / 8] |= (uint8_t)(0x80u >> (X & 7));
            }
        }
        x += w;
    }
}

static void black_pixel(uint8_t *frame, unsigned x, unsigned y)
{
    frame[y * (SSD1681_WIDTH / 8) + x / 8] &= ~(0x80u >> (x % 8));
}

/* Compact uppercase 5x7 glyphs, encoded as five columns, low bit at the top. */
static const uint8_t letters[26][5] = {
    {126,9,9,9,126}, {127,73,73,73,54}, {62,65,65,65,34},
    {127,65,65,34,28}, {127,73,73,73,65}, {127,9,9,9,1},
    {62,65,73,73,122}, {127,8,8,8,127}, {65,65,127,65,65},
    {32,64,65,63,1}, {127,8,20,34,65}, {127,64,64,64,64},
    {127,2,12,2,127}, {127,4,8,16,127}, {62,65,65,65,62},
    {127,9,9,9,6}, {62,65,81,33,94}, {127,9,25,41,70},
    {38,73,73,73,50}, {1,1,127,1,1}, {63,64,64,64,63},
    {31,32,64,32,31}, {63,64,56,64,63}, {99,20,8,20,99},
    {3,4,120,4,3}, {97,81,73,69,67},
};

static void text_at(uint8_t *frame, unsigned x, unsigned y, const char *text, unsigned scale)
{
    if (hires_on && hires && scale) { hires_text((int)x * 2, (int)y, text, scale); return; }
    size_t length = strlen(text);
    if (!length || !scale || length > SSD1681_WIDTH / (6 * scale) ||
        y + 7 * scale > SSD1681_HEIGHT ||
        x + (length * 6 - 1) * scale > SSD1681_WIDTH) return;
    for (; *text; ++text, x += 6 * scale) {
        uint8_t special[5] = {0};
        const uint8_t *glyph = special;
        if (*text >= 'A' && *text <= 'Z') glyph = letters[*text - 'A'];
        else switch (*text) {
            case '0': special[0]=62; special[1]=81; special[2]=73; special[3]=69; special[4]=62; break;
            case '1': special[1]=66; special[2]=127; special[3]=64; break;
            case '2': special[0]=98; special[1]=81; special[2]=73; special[3]=73; special[4]=70; break;
            case '3': special[0]=34; special[1]=65; special[2]=73; special[3]=73; special[4]=54; break;
            case '4': special[0]=24; special[1]=20; special[2]=18; special[3]=127; special[4]=16; break;
            case '5': special[0]=39; special[1]=69; special[2]=69; special[3]=69; special[4]=57; break;
            case '7': special[0]=1; special[1]=113; special[2]=9; special[3]=5; special[4]=3; break;
            case '9': special[0]=6; special[1]=73; special[2]=73; special[3]=73; special[4]=62; break;
            case '-': memset(special, 8, sizeof(special)); break;
            case ':': special[2]=20; break;
            case '6': special[0]=62; special[1]=73; special[2]=73; special[3]=73; special[4]=50; break;
            case '8': special[0]=54; special[1]=73; special[2]=73; special[3]=73; special[4]=54; break;
            case '/': special[0]=64; special[1]=32; special[2]=8; special[3]=2; special[4]=1; break;
            case '.': special[2]=64; break;
            case '>': special[0]=65; special[1]=34; special[2]=20; special[3]=8; break;
            case '_': memset(special, 64, sizeof(special)); break;
            case '<': special[0]=8; special[1]=20; special[2]=34; special[3]=65; break;
            case '%': special[0]=35; special[1]=19; special[2]=8; special[3]=100; special[4]=98; break;
            case ',': special[1]=128 >> 1 | 32; break;
            case '*': special[0]=20; special[1]=8; special[2]=62; special[3]=8; special[4]=20; break;
            case '=':
                for (unsigned i=0;i<5;++i) { special[i]=20; }
                break;
        }
        for (unsigned col=0; col<5; ++col) for (unsigned row=0; row<7; ++row)
            if (glyph[col] & (1u << row))
                for (unsigned dy=0; dy<scale; ++dy) for (unsigned dx=0; dx<scale; ++dx)
                    black_pixel(frame, x + col*scale + dx, y + row*scale + dy);
    }
}

static void centered_text(uint8_t *frame, unsigned y, const char *text, unsigned scale)
{
    if (hires_on && hires && scale && *text) {
        /* Too wide for the 400 px area: shorten with "..." */
        char buf[96];
        snprintf(buf, sizeof buf, "%s", text);
        size_t n = strlen(buf);
        while (n > 3 && hires_width(buf, scale) > 388) { buf[n - 4] = '.'; buf[n - 3] = '.'; buf[n - 2] = '.'; buf[--n] = 0; }
        hires_text((HI - (int)hires_width(buf, scale)) / 2, (int)y, buf, scale);
        return;
    }
    size_t length=strlen(text);
    if(!length || !scale || length>SSD1681_WIDTH/(6*scale))return;
    unsigned width=(length*6-1)*scale;
    text_at(frame,(SSD1681_WIDTH-width)/2,y,text,scale);
}

void screen_draw_message(uint8_t *frame, const char *title,
                                  const char *line1, const char *line2, const char *footer)
{
    frame_clear(frame, 0xff);
    /* A long title is drawn in the smaller font instead of being cut to "..." */
    const bool wide = hires_on && hires && hires_width(title, 2) > 388;
    centered_text(frame, wide ? 58 : 55, title, wide ? 1 : 2);
    centered_text(frame, 94, line1, 1);
    centered_text(frame, 115, line2, 1);
    centered_text(frame, 180, footer, 1);
}

/* Message plus a progress bar (percent 0..100). */
void screen_draw_progress(uint8_t *frame, const char *title, const char *line1,
                          const char *line2, unsigned percent)
{
    screen_draw_message(frame, title, line1, line2, "");
    if (percent > 100) percent = 100;
    const unsigned x0 = 30, x1 = 170, y0 = 140, y1 = 154;
    for (unsigned x = x0; x <= x1; ++x) { black_pixel(frame, x, y0); black_pixel(frame, x, y1); }
    for (unsigned y = y0; y <= y1; ++y) { black_pixel(frame, x0, y); black_pixel(frame, x1, y); }
    const unsigned fill = x0 + 2 + (x1 - x0 - 4) * percent / 100;
    for (unsigned y = y0 + 2; y <= y1 - 2; ++y)
        for (unsigned x = x0 + 2; x < fill; ++x) black_pixel(frame, x, y);
    char pct[8];
    snprintf(pct, sizeof pct, "%u%%", percent);
    centered_text(frame, 162, pct, 1);
}

static void bar(uint8_t *frame, unsigned y0, unsigned percent)
{
    const unsigned x0 = 16, x1 = 184, y1 = y0 + 12;
    if (percent > 100) percent = 100;
    for (unsigned x = x0; x <= x1; ++x) { black_pixel(frame, x, y0); black_pixel(frame, x, y1); }
    for (unsigned y = y0; y <= y1; ++y) { black_pixel(frame, x0, y); black_pixel(frame, x1, y); }
    const unsigned fill = x0 + 2 + (x1 - x0 - 4) * percent / 100;
    for (unsigned y = y0 + 2; y <= y1 - 2; ++y)
        for (unsigned x = x0 + 2; x < fill; ++x) black_pixel(frame, x, y);
}

static void player_text(uint8_t *frame, unsigned y, const char *text, unsigned limit);

/* Sleep screen text under the picture (the picture itself is the overlay). */
void screen_draw_sleep(uint8_t *frame, bool picture, const char *line1, const char *line2, const char *line3)
{
    frame_clear(frame, 0xff);
    if (!picture) centered_text(frame, 50, "STICKY BOY", 2);
    const unsigned y = picture ? 156 : 100;
    player_text(frame, y, line1, 32);
    centered_text(frame, y + 15, line2, 1);
    centered_text(frame, y + 30, line3, 1);
}

/* Screenshot viewer: caption under the picture (overlay) and three tap buttons. */
void screen_draw_viewer(uint8_t *frame, const char *caption, bool prev, bool next)
{
    frame_clear(frame, 0xff);
    player_text(frame, 150, caption, 60);
    static const struct { unsigned x0, x1; const char *label; } b[3] = {{8, 62, "<"}, {72, 128, "BACK"}, {138, 192, ">"}};
    for (unsigned i = 0; i < 3; ++i) {
        if ((i == 0 && !prev) || (i == 2 && !next)) continue;
        for (unsigned x = b[i].x0; x <= b[i].x1; ++x) { black_pixel(frame, x, 166); black_pixel(frame, x, 192); }
        for (unsigned y = 166; y <= 192; ++y) { black_pixel(frame, b[i].x0, y); black_pixel(frame, b[i].x1, y); }
        const unsigned w = hires_on && hires ? hires_width(b[i].label, 1) / 2 : (unsigned)strlen(b[i].label) * 6;
        text_at(frame, (b[i].x0 + b[i].x1) / 2 - w / 2, 175, b[i].label, 1);
    }
}

/* STORAGE page: two labelled bars (used space filled) and a BACK row. */
void screen_draw_storage(uint8_t *frame, const char *label1, const char *text1, unsigned used1,
                         const char *label2, const char *text2, int used2)
{
    frame_clear(frame, 0xff);
    centered_text(frame, 8, "STORAGE", 2);
    text_at(frame, 16, 40, label1, 1);
    bar(frame, 52, used1);
    centered_text(frame, 70, text1, 1);
    text_at(frame, 16, 98, label2, 1);
    if (used2 >= 0) bar(frame, 110, (unsigned)used2);
    centered_text(frame, used2 >= 0 ? 128 : 112, text2, 1);
    /* BACK row like the menus: arrow + word, framed. */
    for (unsigned x = 60; x <= 140; ++x) { black_pixel(frame, x, 160); black_pixel(frame, x, 184); }
    for (unsigned y = 160; y <= 184; ++y) { black_pixel(frame, 60, y); black_pixel(frame, 140, y); }
    centered_text(frame, 169, "< BACK", 1);
}

/* BATTERY page: a big battery drawing filled to the level, the percentage, how long
 * it lasts (or how long until full), then voltage / temperature in small print. */
void screen_draw_battery(uint8_t *frame, int percent, bool usb, const char *big, const char *line1, const char *line2)
{
    frame_clear(frame, 0xff);
    centered_text(frame, 8, "BATTERY", 2);
    const unsigned x0 = 44, x1 = 150, y0 = 34, y1 = 76;
    for (unsigned t = 0; t < 3; ++t) {
        for (unsigned x = x0; x <= x1; ++x) { black_pixel(frame, x, y0 + t); black_pixel(frame, x, y1 - t); }
        for (unsigned y = y0; y <= y1; ++y) { black_pixel(frame, x0 + t, y); black_pixel(frame, x1 - t, y); }
    }
    for (unsigned y = y0 + 13; y <= y1 - 13; ++y) for (unsigned x = x1 + 1; x <= x1 + 6; ++x) black_pixel(frame, x, y);
    const unsigned p = percent < 0 ? 0 : percent > 100 ? 100 : (unsigned)percent;
    const unsigned fill = x0 + 6 + (x1 - x0 - 12) * p / 100;
    for (unsigned y = y0 + 6; y <= y1 - 6; ++y) for (unsigned x = x0 + 6; x < fill; ++x) black_pixel(frame, x, y);
    if (usb) {   /* lightning bolt, white over the fill */
        static const char *bolt[] = {"......####", ".....####.", "....####..", "...####...", "..########",
                                     ".########.", "...####...", "..####....", ".####.....", "####......"};
        const unsigned bx = (x0 + x1) / 2 - 5, by = (y0 + y1) / 2 - 10;
        for (unsigned r = 0; r < 20; ++r)
            for (unsigned c = 0; c < 10; ++c)
                if (bolt[r / 2][c] == '#') {
                    const unsigned x = bx + c, y = by + r;
                    uint8_t *b = &frame[y * (SSD1681_WIDTH / 8) + x / 8];
                    *b ^= (uint8_t)(0x80u >> (x % 8));   /* invert: visible on fill and on white */
                }
    }
    centered_text(frame, 88, big, 2);
    centered_text(frame, 116, line1, 1);
    centered_text(frame, 132, line2, 1);
    for (unsigned x = 60; x <= 140; ++x) { black_pixel(frame, x, 160); black_pixel(frame, x, 184); }
    for (unsigned y = 160; y <= 184; ++y) { black_pixel(frame, 60, y); black_pixel(frame, 140, y); }
    centered_text(frame, 169, "< BACK", 1);
}

/* User filenames can contain lowercase or characters outside this tiny font. */
static void player_text_scaled(uint8_t *frame, unsigned y, const char *text, unsigned limit, unsigned scale)
{
    char clipped[72];
    unsigned i = 0;
    if (hires_on && hires) limit = sizeof clipped - 1;   /* width decides; centered_text shortens */
    for (; i < limit && text[i]; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (!(hires_on && hires) && ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        clipped[i] = ch >= 32 && ch < 127 ? (char)ch : '-';
    }
    clipped[i] = 0;
    centered_text(frame, y, clipped, scale);
}

static void player_text(uint8_t *frame, unsigned y, const char *text, unsigned limit)
{
    player_text_scaled(frame, y, text, limit, 1);
}

/* System tag pill for GAMES list rows (marker byte 0x10..0x14 at the start of an item). */
static const char *const system_tags[5] = {"GB", "GBC", "GG", "NES", "SNES"};
static bool item_tag(const char *item) { return item && (unsigned char)item[0] >= 0x10 && (unsigned char)item[0] <= 0x14; }
enum { TAG_X = 9, TAG_W = 31 };   /* canvas pixels: pill from x 9 to 39, fits "SNES" */
static void draw_tag(uint8_t *frame, unsigned y_mid, const char *tag)
{
    const unsigned y0 = y_mid - 5, h = 11, len = (unsigned)strlen(tag), tw = len * 6 - 1;
    for (unsigned y = y0; y < y0 + h; ++y)
        for (unsigned x = TAG_X; x < TAG_X + TAG_W; ++x) {
            const bool corner = (y == y0 || y == y0 + h - 1) && (x == TAG_X || x == TAG_X + TAG_W - 1);
            if (!corner) black_pixel(frame, x, y);
        }
    unsigned x = TAG_X + (TAG_W - tw) / 2;
    for (const char *c = tag; *c; ++c, x += 6) {
        const uint8_t *g = letters[*c - 'A'];
        for (unsigned col = 0; col < 5; ++col) for (unsigned row = 0; row < 7; ++row)
            if (g[col] & (1u << row)) frame[(y0 + 2 + row) * 25 + (x + col) / 8] |= (uint8_t)(0x80u >> ((x + col) % 8));
    }
}
/* Name text for a tagged row: centred in the space right of the pill, shortened with "...". */
static void tagged_text(uint8_t *frame, unsigned y, const char *text, unsigned scale)
{
    char buf[72];
    unsigned i = 0;
    for (; i < sizeof buf - 1 && text[i]; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (!(hires_on && hires) && ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        buf[i] = ch >= 32 && ch < 127 ? (char)ch : '-';
    }
    buf[i] = 0;
    if (hires_on && hires && scale) {
        const int left = (TAG_X + TAG_W + 4) * 2, right = 392;
        size_t n = strlen(buf);
        while (n > 3 && (int)hires_width(buf, scale) > right - left) { buf[n - 4] = '.'; buf[n - 3] = '.'; buf[n - 2] = '.'; buf[--n] = 0; }
        hires_text(left + (right - left - (int)hires_width(buf, scale)) / 2, (int)y, buf, scale);
        return;
    }
    const unsigned left = TAG_X + TAG_W + 3, room = (192 - left) / (6 * scale);
    if (strlen(buf) > room) buf[room] = 0;
    text_at(frame, left, y, buf, scale);
}

static unsigned menu_rows = 6, menu_top = 16;
static int arrow_up_y = -1, arrow_down_y = -1;   /* where the last menu drew its arrows (-1 = none) */
static bool menu_fixed;
unsigned screen_menu_rows(void) { return menu_rows; }

void screen_draw_menu(uint8_t *frame, const char *title, const char *subtitle,
                              const char *const *items, unsigned count, unsigned selected)
{
    frame_clear(frame, 0xff);
    (void)title;
    /* A subtitle starting with \x02 is a small header line above a separator;
     * the list then shows 5 rows below it instead of 6 centred rows. */
    const bool header = subtitle && subtitle[0] == '\x02';
    const bool picture = subtitle && subtitle[0] == '\x03';   /* rows below a 192x192 picture */
    const unsigned rows = header ? 5 : picture ? 3 : 6;
    if (header) {
        player_text(frame, 4, subtitle + 1, 32);
        for (unsigned x = 8; x < 192; ++x) black_pixel(frame, x, 16);
    }
    unsigned scale = 2;
    for (unsigned i=0;i<count;++i) {
        const bool tag = item_tag(items[i]);
        const char *t = tag ? items[i] + 1 : items[i];
        if (hires_on && hires ? hires_width(t, 2) > (tag ? 300u : 372u) : strlen(t) > (tag ? 11u : 16u)) scale = 1;
    }
    unsigned first = (selected / rows) * rows;
    unsigned visible = count - first < rows ? count - first : rows;
    unsigned top = header ? 30 : picture ? 112 : (SSD1681_HEIGHT - visible * 28) / 2;
    menu_rows = rows; menu_top = top; menu_fixed = header || picture;
    for (unsigned row = 0; row < visible; ++row) {
        unsigned y = top + row * 28 + (scale==2 ? 7 : 10);
        const char *it = items[first + row];
        if (item_tag(it)) {
            draw_tag(frame, top + row * 28 + 14, system_tags[(unsigned char)it[0] - 0x10]);
            tagged_text(frame, y, it + 1, scale);
        } else player_text_scaled(frame, y, it, scale==2 ? 16 : 30, scale);
        if (first + row == selected)
            for (unsigned yy = top + row * 28 + 4; yy < top + row * 28 + 24; ++yy)
                for (unsigned x = 5; x < 195; ++x) frame[yy * 25 + x / 8] ^= 0x80u >> (x % 8);
    }
    /* More above / below: small solid triangles, centred. */
    const unsigned pages = (count + rows - 1) / rows, page = first / rows;
    const unsigned up_y = header ? 20 : picture ? 104 : top - 9,
                   down_y = header ? 30 + rows * 28 + 2 : top + visible * 28 + 3;
    arrow_up_y = page > 0 ? (int)up_y : -1;
    arrow_down_y = page + 1 < pages ? (int)down_y : -1;
    if (page > 0)
        for (unsigned r = 0; r < 5; ++r)
            for (unsigned x = 100 - r * 2; x <= 100 + r * 2; ++x) black_pixel(frame, x, up_y + r);
    if (page + 1 < pages)
        for (unsigned r = 0; r < 5; ++r)
            for (unsigned x = 100 - r * 2; x <= 100 + r * 2; ++x) black_pixel(frame, x, down_y + 4 - r);
    if (pages > 1) {   /* "2/3" at the bottom right */
        char pg[24];
        snprintf(pg, sizeof pg, "%u/%u", page + 1, pages);
        text_at(frame, 192 - (unsigned)strlen(pg) * 6, down_y - 1, pg, 1);
    }
}

/* Gameplay conversion fills x=20..179, y=28..171. The remaining pixels
 * form a 20px side bezel and a 28px top/bottom bezel. */
void screen_draw_hud(uint8_t *frame)
{
    frame_clear(frame, 0);
    /* Bitmap glyphs for I N K B O Y, 7 bits wide by 9 rows. */
    static const uint8_t glyphs[6][9] = {
        {127,127,28,28,28,28,28,127,127},
        {99,115,123,123,111,111,103,99,99},
        {99,103,110,124,120,124,110,103,99},
        {126,127,99,99,126,127,99,127,126},
        {62,127,99,99,99,99,99,127,62},
        {99,99,99,54,28,28,28,28,28},
    };
    unsigned left = 47;
    for (unsigned letter = 0; letter < 6; ++letter) {
        if (letter == 3) left += 8;
        for (unsigned row = 0; row < 9; ++row)
            for (unsigned col = 0; col < 7; ++col) {
                if (!(glyphs[letter][row] & (0x40u >> col))) continue;
                unsigned x = left + 2 * (col + (8 - row) / 3);
                unsigned y = 5 + 2 * row;
                for (unsigned dy = 0; dy < 2; ++dy)
                    for (unsigned dx = 0; dx < 2; ++dx)
                        frame[(y + dy) * 25 + (x + dx) / 8] |= 0x80u >> ((x + dx) % 8);
            }
        left += 16;
    }
    hires_on = false;
    centered_text(frame, 184, "TOUCH BELOW", 1);
    hires_on = true;
}

void screen_draw_fps(uint8_t *frame, unsigned tenths)
{
    char label[16];
    if (tenths>999) tenths=999;
    snprintf(label,sizeof(label),"FPS %2u.%u",tenths/10,tenths%10);
    /* Render black text on white, then invert only the bottom bezel; the viewport and top logo
     * are untouched. */
    memset(frame+172*25,0xff,28*25);
    hires_on = false;
    centered_text(frame,180,label,2);
    hires_on = true;
    for (unsigned i=172*25;i<SSD1681_FRAME_BYTES;++i) frame[i]^=0xff;
}

void screen_draw_gray_motion_labels(uint8_t *frame, unsigned state, bool paused)
{
    static const char *names[] = {"K", "D", "L", "W"};
    char status[40];
    frame_clear(frame, 0xff);
    snprintf(status,sizeof(status),"GRAYSCALE TEST / %s",
             paused ? "PAUSED" : state==0 ? "PREPARE" : state==1 ? "5S SWEEP" : "1S HOLD");
    player_text(frame, 3, status, 32);
    player_text(frame, 16, "LEFT BG / RIGHT PATCH", 32);
    for (unsigned bg=0; bg<4; ++bg) {
        text_at(frame, 5, 28+bg*36+14, names[bg], 1);
        for (unsigned lane=0; lane<3; ++lane)
            text_at(frame, 188, 28+bg*36+lane*12+2, names[gray_motion_patch(bg,lane)], 1);
    }
    player_text(frame, 178, "BOOT/A PAUSE PWR/START REPLAY", 32);
    player_text(frame, 190, "SELECT CLEAN HOLD PWR BACK", 32);
}

void screen_draw_value_menu(uint8_t *frame, const char *value, const char *const *items, unsigned selected)
{
    frame_clear(frame, 0xff);
    player_text(frame, 65, value, 32);
    for (unsigned row = 0; row < 2; ++row) {
        unsigned y = 105 + row * 30;
        player_text(frame, y, items[row], 30);
        if (row == selected)
            for (unsigned yy = y - 6; yy < y + 14; ++yy)
                for (unsigned x = 5; x < 195; ++x) frame[yy * 25 + x / 8] ^= 0x80u >> (x % 8);
    }
}

static bool controller_shape(int x, int y)
{
    if (y<1 || y>11 || x<0 || x>17) return false;
    if (y==1) return x>=4 && x<=13;
    if (y==2) return x>=2 && x<=15;
    if (y<=8) return x>=1 && x<=16;
    if (y==9) return true;
    if (y==10) return x<=4 || x>=13;
    return (x>=1 && x<=3) || (x>=14 && x<=16);
}

/* A compact status badge above the centered Home/Controller list. */
void screen_draw_controller_status(uint8_t *frame, controller_status_t status)
{
    static const char *labels[] = {"TOUCH OFF", "TOUCH WAIT", "TOUCH", "USB OFF", "USB WAIT", "USB", "USB: PC"};
    if ((unsigned)status > CONTROLLER_USB_PC) return;
    bool connected = status == CONTROLLER_TOUCH_CONNECTED || status == CONTROLLER_USB_CONNECTED;
    unsigned width = 20 + (unsigned)strlen(labels[status]) * 6;
    unsigned left = (SSD1681_WIDTH - width) / 2;
    if (status == CONTROLLER_USB_PC) {
        for (unsigned y=0;y<10;++y) for(unsigned x=0;x<16;++x)
            if (!x || x==15 || !y || y==9) black_pixel(frame,left+x,10+y);
        for(unsigned x=0;x<18;++x) black_pixel(frame,left+x,21);
    } else {
        /* Gamepad silhouette, solid when connected and crossed when waiting/off. */
        for(unsigned y=0;y<12;++y) for(unsigned x=0;x<18;++x) {
            bool body = controller_shape((int)x,(int)y);
            bool outline = body && (!controller_shape((int)x-1,(int)y) || !controller_shape((int)x+1,(int)y) ||
                                    !controller_shape((int)x,(int)y-1) || !controller_shape((int)x,(int)y+1));
            bool controls = (x==5 && y>=4 && y<=7) || (y==5 && x>=3 && x<=7) ||
                            (x==12 && y==5) || (x==14 && y==7);
            if (body && (connected ? !controls : outline || controls)) black_pixel(frame,left+x,10+y);
        }
        if (!connected) for(unsigned i=0;i<16;++i) black_pixel(frame,left+1+i,9+i*12/16);
    }
    text_at(frame,left+23,13,labels[status],1);
}

/* Sticky: QR page for "Add games". Title on top, QR in the middle, three
 * short text lines below. Falls back to text only if the payload is too long. */
#include "qrcodegen.h"
void screen_draw_qr_page(uint8_t *frame, const char *title, const char *payload,
                         const char *line1, const char *line2, const char *footer)
{
    frame_clear(frame, 0xff);
    player_text_scaled(frame, 4, title, 16, 2);
    static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
    static uint8_t temp[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
    if (payload && qrcodegen_encodeText(payload, temp, qr, qrcodegen_Ecc_MEDIUM, 1, 6,
                                        qrcodegen_Mask_AUTO, true)) {
        const int size = qrcodegen_getSize(qr);
        const int room = 138; /* canvas pixels between title and text */
        int scale = room / (size + 4);
        if (scale > 4) scale = 4;
        if (scale < 1) scale = 1;
        const int px = (SSD1681_WIDTH - size * scale) / 2;
        const int py = 24 + (room - size * scale) / 2;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                if (qrcodegen_getModule(qr, x, y))
                    for (int dy = 0; dy < scale; ++dy)
                        for (int dx = 0; dx < scale; ++dx)
                            black_pixel(frame, (unsigned)(px + x * scale + dx), (unsigned)(py + y * scale + dy));
    }
    player_text(frame, 166, line1, 33);
    player_text(frame, 177, line2, 33);
    player_text(frame, 190, footer, 33);
}

/* Sticky: hit-test for tapping menus. Canvas coords (200x200). Returns the
 * visible row index (0-based within the current page) or -1. */
/* Tap on a page arrow: -1 = previous page, 1 = next page, 0 = neither.
 * The touch area is wider and taller than the small triangle. */
int screen_menu_arrow_at(int cx, int cy)
{
    if (cx < 40 || cx > 160) return 0;
    if (arrow_up_y >= 0 && cy >= arrow_up_y - 8 && cy <= arrow_up_y + 9) return -1;
    if (arrow_down_y >= 0 && cy >= arrow_down_y - 4 && cy <= arrow_down_y + 14) return 1;
    return 0;
}

int screen_menu_row_at(const char *const *items, unsigned count, unsigned selected, int cx, int cy)
{
    (void)items;
    if (cx < 5 || cx >= 195) return -1;
    const unsigned rows = menu_rows;
    unsigned first = (selected / rows) * rows;
    unsigned visible = count - first < rows ? count - first : rows;
    int top = menu_fixed ? (int)menu_top : (SSD1681_HEIGHT - (int)visible * 28) / 2;
    if (cy < top) return -1;
    int row = (cy - top) / 28;
    return row < (int)visible ? row : -1;
}

int screen_value_menu_row_at(int cx, int cy)
{
    if (cx < 5 || cx >= 195) return -1;
    for (int row = 0; row < 2; ++row) {
        int y = 105 + row * 30;
        if (cy >= y - 12 && cy < y + 18) return row;
    }
    return -1;
}
