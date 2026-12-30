#include "gg_core.h"
#include "z80.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define GG_ALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define GG_FAST_ALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define GG_FREE(p) heap_caps_free(p)
#else
#define GG_ALLOC(n) calloc(1, (n))
#define GG_FAST_ALLOC(n) calloc(1, (n))
#define GG_FREE(p) free(p)
#endif

/* NTSC timing: 228 Z80 cycles per line, 262 lines per frame. */
enum { CYCLES_PER_LINE = 228, LINES = 262, ACTIVE = 192,
       GG_X = 48, GG_Y = 24, GG_W = 160, GG_H = 144, PACKED_ROW = 40,
       CART_RAM = 32 * 1024 };

/* Everything that goes into a checkpoint lives in this struct. */
typedef struct {
    uint32_t magic;
    uint8_t ram[8192];
    uint8_t vram[16384];
    uint8_t cram[64];
    uint8_t reg[16];
    uint16_t addr;
    uint8_t code, latch, latch_pending, buffer, status, line_counter;
    uint8_t line_irq_pending, frame_irq_pending;
    uint8_t cram_latch;
    uint8_t bank[3], ram_ctl;
    uint16_t vcount;
    uint8_t cart_ram[CART_RAM];
    uint8_t picture[PACKED_ROW * GG_H];   /* last frame, so a resumed game shows at once */
    unsigned long frame_end;
    z80 cpu;   /* function pointers are restored after loading */
} gg_state_t;

static gg_state_t *s;
static const uint8_t *rom;
static size_t rom_size;
static unsigned rom_banks;
static uint8_t *frame;          /* packed 2bpp, 160x144, shade 0 = white */
static uint8_t joy = 0xFF, start_btn = 0x80;
static bool save_dirty;
static int lift = 12;
static uint8_t shade_of[32];    /* CRAM entry -> shade 0..3 (rebuilt when CRAM changes) */
static bool shades_stale = true;
static uint8_t *line_buf;       /* 256 colour indices for the current line */

/* ---- memory ---- */
static inline uint8_t rom_byte(unsigned bank, uint16_t off)
{
    const size_t a = (size_t)(bank % rom_banks) * 0x4000u + off;
    return a < rom_size ? rom[a] : 0xFF;
}

static uint8_t mem_read(void *u, uint16_t a)
{
    (void)u;
    if (a < 0x0400) return rom[a];
    if (a < 0x4000) return rom_byte(s->bank[0], a);
    if (a < 0x8000) return rom_byte(s->bank[1], a - 0x4000);
    if (a < 0xC000) {
        if (s->ram_ctl & 0x08) return s->cart_ram[((s->ram_ctl & 0x04) ? 0x4000 : 0) + (a - 0x8000)];
        return rom_byte(s->bank[2], a - 0x8000);
    }
    return s->ram[a & 0x1FFF];
}

static void mem_write(void *u, uint16_t a, uint8_t v)
{
    (void)u;
    if (a >= 0xC000) {
        s->ram[a & 0x1FFF] = v;
        if (a >= 0xFFFC) {   /* Sega mapper registers */
            if (a == 0xFFFC) s->ram_ctl = v;
            else s->bank[a - 0xFFFD] = v;
        }
        return;
    }
    if (a >= 0x8000 && (s->ram_ctl & 0x08)) {
        uint8_t *p = &s->cart_ram[((s->ram_ctl & 0x04) ? 0x4000 : 0) + (a - 0x8000)];
        if (*p != v) { *p = v; save_dirty = true; }
    }
}

/* ---- VDP ---- */
static bool irq_line(void)
{
    return ((s->status & 0x80) && (s->reg[1] & 0x20)) || (s->line_irq_pending && (s->reg[0] & 0x10));
}

static void vdp_control(uint8_t v)
{
    if (!s->latch_pending) { s->latch = v; s->latch_pending = 1; s->addr = (s->addr & 0x3F00) | v; return; }
    s->latch_pending = 0;
    s->code = v >> 6;
    s->addr = (uint16_t)(((v & 0x3F) << 8) | s->latch);
    if (s->code == 0) { s->buffer = s->vram[s->addr & 0x3FFF]; s->addr = (s->addr + 1) & 0x3FFF; }
    else if (s->code == 2) s->reg[v & 0x0F] = s->latch;
}

static void vdp_data(uint8_t v)
{
    s->latch_pending = 0;
    if (s->code == 3) {   /* Game Gear CRAM: 12-bit colours, written as byte pairs */
        if (!(s->addr & 1)) s->cram_latch = v;
        else {
            const unsigned i = (s->addr & 0x3E);
            s->cram[i] = s->cram_latch; s->cram[i + 1] = v & 0x0F;
            shades_stale = true;
        }
    } else s->vram[s->addr & 0x3FFF] = v;
    s->buffer = v;
    s->addr = (s->addr + 1) & 0x3FFF;
}

static uint8_t vdp_read_data(void)
{
    s->latch_pending = 0;
    const uint8_t r = s->buffer;
    s->buffer = s->vram[s->addr & 0x3FFF];
    s->addr = (s->addr + 1) & 0x3FFF;
    return r;
}

static uint8_t vdp_read_status(void)
{
    const uint8_t r = s->status | 0x1F;
    s->status = 0; s->line_irq_pending = 0; s->latch_pending = 0;
    return r;
}

static uint8_t vcounter(void)
{
    const unsigned v = s->vcount;
    return (uint8_t)(v <= 0xDA ? v : v - 6);   /* NTSC 192-line jump */
}

/* ---- ports ---- */
static uint8_t port_in(z80 *z, uint8_t p)
{
    (void)z;
    if (p == 0x00) return (uint8_t)(start_btn | 0x40);   /* bit7 START (0 = pressed), bit6 overseas */
    if (p < 0x07) return p == 0x01 ? 0x7F : p == 0x05 ? 0x00 : 0xFF;
    switch (p & 0xC1) {
    case 0x40: return vcounter();
    case 0x41: return 0;
    case 0x80: return vdp_read_data();
    case 0x81: return vdp_read_status();
    case 0xC0: return joy;
    case 0xC1: return 0xFF;
    default: return 0xFF;
    }
}

static void port_out(z80 *z, uint8_t p, uint8_t v)
{
    (void)z;
    if (p < 0x07) return;   /* Game Gear serial / stereo: ignored */
    switch (p & 0xC1) {
    case 0x80: vdp_data(v); break;
    case 0x81: vdp_control(v); break;
    default: break;          /* memory/IO control, PSG */
    }
}

/* ---- rendering ---- */
static void rebuild_shades(void)
{
    for (unsigned i = 0; i < 32; ++i) {
        const unsigned c = s->cram[i * 2] | (s->cram[i * 2 + 1] << 8);
        const unsigned r = c & 15, g = (c >> 4) & 15, b = (c >> 8) & 15;
        int y = (int)((r * 77 + g * 150 + b * 29) * 31 / (255 * 15));   /* 0..31 */
        y += lift * y * (31 - y) / 248;                                  /* same lift as GBC LIGHT */
        if (y > 31) y = 31;
        shade_of[i] = (uint8_t)(y >= 24 ? 0 : y >= 15 ? 1 : y >= 7 ? 2 : 3);
    }
    shades_stale = false;
}

static void render_line(unsigned line)
{
    uint8_t *out = line_buf;               /* colour index 0..31, plus bit 7 = bg priority */
    const uint8_t backdrop = (uint8_t)(16 + (s->reg[7] & 15));
    if (!(s->reg[1] & 0x40)) { memset(out, backdrop, 256); goto sprites_done; }
    {
        const unsigned name = (unsigned)(s->reg[2] & 0x0E) << 10;
        const unsigned sx = (line < 16 && (s->reg[0] & 0x40)) ? 0 : s->reg[8];
        const unsigned sy = s->reg[9];
        for (unsigned col = 0; col < 32; ++col) {
            const unsigned yy = (col >= 24 && (s->reg[0] & 0x80)) ? line : (line + sy) % 224;
            const unsigned row = yy >> 3;
            const unsigned ent = name + row * 64 + col * 2;
            const unsigned w = s->vram[ent & 0x3FFF] | (s->vram[(ent + 1) & 0x3FFF] << 8);
            const unsigned tile = w & 0x1FF;
            unsigned ty = yy & 7;
            if (w & 0x400) ty = 7 - ty;
            const uint8_t *t = &s->vram[(tile * 32 + ty * 4) & 0x3FFF];
            const uint8_t pal = (w & 0x800) ? 16 : 0, pri = (w & 0x1000) ? 0x80 : 0;
            for (unsigned px = 0; px < 8; ++px) {
                const unsigned bit = (w & 0x200) ? px : 7 - px;
                const unsigned ci = ((t[0] >> bit) & 1) | (((t[1] >> bit) & 1) << 1) |
                                    (((t[2] >> bit) & 1) << 2) | (((t[3] >> bit) & 1) << 3);
                const unsigned x = (col * 8 + px + sx) & 255;
                out[x] = (uint8_t)(pal + ci) | (ci ? pri : 0);
            }
        }
    }
    {   /* sprites: up to 8 per line, first in the table wins */
        const unsigned sat = (unsigned)(s->reg[5] & 0x7E) << 7;
        const unsigned h = (s->reg[1] & 0x02) ? 16 : 8;
        const unsigned base = (s->reg[6] & 0x04) ? 256 : 0;
        unsigned found = 0;
        uint8_t drawn[256];
        memset(drawn, 0, sizeof drawn);
        for (unsigned i = 0; i < 64; ++i) {
            const unsigned y = s->vram[(sat + i) & 0x3FFF];
            if (y == 0xD0) break;
            const unsigned top = (y + 1) & 255;
            const unsigned dy = (line - top) & 255;
            if (dy >= h) continue;
            if (++found > 8) { s->status |= 0x40; break; }
            int x = s->vram[(sat + 0x80 + i * 2) & 0x3FFF];
            if (s->reg[0] & 0x08) x -= 8;
            unsigned tile = s->vram[(sat + 0x81 + i * 2) & 0x3FFF];
            if (h == 16) tile &= ~1u;
            tile += base;
            const uint8_t *t = &s->vram[((tile * 32) + dy * 4) & 0x3FFF];
            for (unsigned px = 0; px < 8; ++px) {
                const int X = x + (int)px;
                if (X < 0 || X > 255) continue;
                const unsigned bit = 7 - px;
                const unsigned ci = ((t[0] >> bit) & 1) | (((t[1] >> bit) & 1) << 1) |
                                    (((t[2] >> bit) & 1) << 2) | (((t[3] >> bit) & 1) << 3);
                if (!ci) continue;
                if (drawn[X]) { s->status |= 0x20; continue; }
                drawn[X] = 1;
                if (!(out[X] & 0x80)) out[X] = (uint8_t)(16 + ci);
            }
        }
    }
sprites_done:;
}

static void output_line(unsigned line)
{
    if (line < GG_Y || line >= GG_Y + GG_H) return;
    if (shades_stale) rebuild_shades();
    uint8_t *dst = frame + (line - GG_Y) * PACKED_ROW;
    memset(dst, 0, PACKED_ROW);
    for (unsigned x = 0; x < GG_W; ++x) {
        const unsigned sh = shade_of[line_buf[GG_X + x] & 0x1F];
        dst[x / 4] |= (uint8_t)(sh << ((x & 3) * 2));
    }
}

/* ---- API ---- */
static unsigned bank_count(size_t size) { return (unsigned)((size + 0x3FFF) / 0x4000); }

bool gg_validate_rom(const uint8_t *r, size_t size)
{
    return r && size >= 0x8000 && size <= 1024 * 1024 && (size % 0x2000) == 0;
}

static void hook_cpu(void)
{
    s->cpu.read_byte = mem_read; s->cpu.write_byte = mem_write;
    s->cpu.port_in = port_in; s->cpu.port_out = port_out; s->cpu.userdata = NULL;
}

bool gg_init(const uint8_t *r, size_t size, uint8_t *packed)
{
    gg_shutdown();
    if (!gg_validate_rom(r, size) || !packed) return false;
    s = GG_ALLOC(sizeof *s);
    line_buf = GG_FAST_ALLOC(256);
    if (!s || !line_buf) { gg_shutdown(); return false; }
    rom = r; rom_size = size; rom_banks = bank_count(size); frame = packed;
    s->magic = 0x47473031;   /* "GG01" */
    s->bank[0] = 0; s->bank[1] = 1; s->bank[2] = 2;
    memset(s->cart_ram, 0xFF, sizeof s->cart_ram);   /* blank battery RAM, as on a new cart */
    z80_init(&s->cpu);
    hook_cpu();
    s->cpu.sp = 0xDFF0;
    s->cpu.interrupt_mode = 1;
    joy = 0xFF; start_btn = 0x80; save_dirty = false; shades_stale = true;
    memset(frame, 0, PACKED_ROW * GG_H);
    return true;
}

void gg_shutdown(void)
{
    GG_FREE(s); s = NULL;
    GG_FREE(line_buf); line_buf = NULL;
    rom = NULL; rom_size = 0; frame = NULL;
}

void gg_frame(bool skip_render)
{
    if (!s) return;
    /* Count cycles from 0 each frame (keeping the overshoot), so the counter never wraps. */
    s->cpu.cyc = s->cpu.cyc > s->frame_end ? s->cpu.cyc - s->frame_end : 0;
    for (unsigned line = 0; line < LINES; ++line) {
        s->vcount = (uint16_t)line;
        const unsigned long end = (unsigned long)(line + 1) * CYCLES_PER_LINE;
        while (s->cpu.cyc < end) {
            s->cpu.int_pending = irq_line();
            z80_step(&s->cpu);
        }
        if (line < ACTIVE) {
            if (!skip_render && line >= GG_Y && line < GG_Y + GG_H) { render_line(line); output_line(line); }
            else if (line >= GG_Y && line < GG_Y + GG_H) { /* skipped frame: keep old picture */ }
        }
        /* Line counter: counts down on lines 0..192, reloads elsewhere. */
        if (line <= ACTIVE) {
            if (s->line_counter == 0) { s->line_counter = s->reg[10]; s->line_irq_pending = 1; }
            else --s->line_counter;
        } else s->line_counter = s->reg[10];
        if (line == ACTIVE) s->status |= 0x80;   /* frame interrupt at the start of vblank */
    }
    s->frame_end = (unsigned long)LINES * CYCLES_PER_LINE;
}

void gg_buttons(uint8_t p)
{
    /* Port DC: bit0 up, 1 down, 2 left, 3 right, 4 button 1, 5 button 2 (0 = pressed).
     * Our B (left round button) = 1, A (right) = 2, START = START. */
    uint8_t j = 0xFF;
    if (p & 64) j &= (uint8_t)~0x01;
    if (p & 128) j &= (uint8_t)~0x02;
    if (p & 32) j &= (uint8_t)~0x04;
    if (p & 16) j &= (uint8_t)~0x08;
    if (p & 2) j &= (uint8_t)~0x10;
    if (p & 1) j &= (uint8_t)~0x20;
    joy = j;
    start_btn = (p & 8) ? 0x00 : 0x80;
}

void gg_set_lift(int l) { lift = l < 0 ? 0 : l > 16 ? 16 : l; shades_stale = true; }

size_t gg_save_size(void) { return CART_RAM; }
bool gg_save_dirty(void) { return save_dirty; }
void gg_save_clean(void) { save_dirty = false; }
bool gg_save_copy(uint8_t *dst, size_t size)
{
    if (!s || size != CART_RAM) return false;
    memcpy(dst, s->cart_ram, CART_RAM);
    return true;
}
bool gg_save_load(const uint8_t *src, size_t size)
{
    if (!s || size != CART_RAM) return false;
    memcpy(s->cart_ram, src, CART_RAM);
    save_dirty = false;
    return true;
}

size_t gg_state_size(void) { return sizeof(gg_state_t); }
bool gg_state_copy(uint8_t *dst, size_t size)
{
    if (!s || size != sizeof *s) return false;
    memcpy(s->picture, frame, sizeof s->picture);
    memcpy(dst, s, sizeof *s);
    return true;
}
bool gg_state_load(const uint8_t *src, size_t size)
{
    if (!s || size != sizeof *s || ((const gg_state_t *)src)->magic != 0x47473031) return false;
    memcpy(s, src, sizeof *s);
    memcpy(frame, s->picture, sizeof s->picture);
    hook_cpu();
    shades_stale = true;
    return true;
}
uint16_t gg_pc(void) { return s ? s->cpu.pc : 0; }
