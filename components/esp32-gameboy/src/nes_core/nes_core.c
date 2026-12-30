#include "nes_core.h"
#include "agnes.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#define NES_ALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define NES_FREE(p) heap_caps_free(p)
#else
#define NES_ALLOC(n) calloc(1, (n))
#define NES_FREE(p) free(p)
#endif

enum { W = 256, H = 240, PICTURE_EVERY = 4,   /* draw 1 frame in 4 (15/s, the screen shows ~12) */
       PACKED_ROW = 40, GB_W = 160, GB_H = 144 };

static agnes_t *nes;
static const uint8_t *rom_data;
static uint8_t *packed;                 /* 160x144 2-bit copy (shade 0 = white) */
static uint8_t *pictures[2];            /* double buffer of 256x240 colour indices */
static const uint8_t *volatile shown;   /* newest complete picture for the display */
static volatile uint32_t counter;
static uint8_t shade[64];
static uint8_t light[64];   /* same brightness before the 4-shade split, 0..31 (finer greys) */
static int lift = 12;
static unsigned frame_no;
static volatile bool picture_wanted = true;   /* the screen asks for the next picture */
static uint8_t *save_seen;              /* last saved copy of the work RAM */
static bool battery;

static void build_shades(void)
{
    const uint8_t *rgb = agnes_palette_rgb();
    for (unsigned i = 0; i < 64; ++i) {
        const unsigned r = rgb[i * 4], g = rgb[i * 4 + 1], b = rgb[i * 4 + 2];
        int y = (int)((r * 77 + g * 150 + b * 29) >> 8) * 31 / 255;   /* 0..31 */
        y += lift * y * (31 - y) / 248;                                /* same lift as GBC LIGHT */
        if (y > 31) y = 31;
        light[i] = (uint8_t)y;
        shade[i] = (uint8_t)(y >= 24 ? 0 : y >= 15 ? 1 : y >= 7 ? 2 : 3);
    }
}

bool nes_validate_rom(const uint8_t *rom, size_t size)
{
    if (!rom || size < 16 + 16384 || memcmp(rom, "NES\x1a", 4)) return false;
    unsigned mapper = (unsigned)agnes_ines_mapper(rom);
    if (mapper == 206) mapper = 4;   /* Tengen/Namco 108: handled as MMC3 */
    const size_t need = 16 + ((rom[6] & 4) ? 512 : 0) + (size_t)rom[4] * 16384 + (size_t)rom[5] * 8192;
    return (mapper == 0 || mapper == 1 || mapper == 2 || mapper == 3 || mapper == 4 || mapper == 7 || mapper == 66) && need <= size;
}

size_t nes_rom_save_size(const uint8_t *rom, size_t size)
{
    if (!nes_validate_rom(rom, size)) return 0;
    unsigned mapper = (unsigned)agnes_ines_mapper(rom);
    if (mapper == 206) mapper = 4;   /* Tengen/Namco 108: handled as MMC3 */
    return ((rom[6] & 2) && (mapper == 1 || mapper == 4)) ? 8192 : 0;
}

bool nes_init(const uint8_t *rom, size_t size, uint8_t *packed_frame)
{
    nes_shutdown();
    if (!nes_validate_rom(rom, size) || !packed_frame) return false;
    nes = agnes_make();
    pictures[0] = NES_ALLOC(W * H);
    pictures[1] = NES_ALLOC(W * H);
    save_seen = NES_ALLOC(8192);
    if (!nes || !pictures[0] || !pictures[1] || !save_seen ||
        !agnes_load_ines_data(nes, (void *)rom, size)) { nes_shutdown(); return false; }
    battery = nes_rom_save_size(rom, size) != 0;
    rom_data = rom;
#ifdef ESP_PLATFORM
    ESP_LOGI("nes", "NES_STATE_RAM,%s,bytes,%u,internal_free,%u,internal_largest,%u",
             esp_ptr_internal(nes) ? "internal" : "psram", (unsigned)agnes_state_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#endif
    packed = packed_frame;
    memset(packed, 0, PACKED_ROW * GB_H);
    shown = pictures[0];
    frame_no = 0; counter = 0; picture_wanted = true;
    build_shades();
    return true;
}

void nes_shutdown(void)
{
    shown = NULL;
    if (nes) agnes_destroy(nes);
    nes = NULL;
    NES_FREE(pictures[0]); NES_FREE(pictures[1]); pictures[0] = pictures[1] = NULL;
    NES_FREE(save_seen); save_seen = NULL;
    packed = NULL;
}

static void publish(void)
{
    const uint8_t *src = agnes_screen_indices(nes);
    uint8_t *dst = (shown == pictures[0]) ? pictures[1] : pictures[0];
    memcpy(dst, src, W * H);
    shown = dst;
    ++counter;
    /* small copy for screenshots / sleep screen */
    for (unsigned y = 0; y < GB_H; ++y) {
        uint8_t *row = packed + y * PACKED_ROW;
        memset(row, 0, PACKED_ROW);
        const unsigned ny = 8 + y * 224 / GB_H;   /* skip the 8 overscan lines top and bottom */
        for (unsigned x = 0; x < GB_W; ++x) {
            const unsigned nx = x * W / GB_W;
            row[x / 4] |= (uint8_t)(shade[src[ny * W + nx] & 63] << ((x & 3) * 2));
        }
    }
}

void nes_frame(bool skip_render)
{
    if (!nes) return;
    /* Draw when the screen has asked for a picture (it asks as soon as it starts showing
     * the previous one), or every 30th frame as a fallback, so the screen never waits
     * for the emulator's own timer. */
    const bool draw = !skip_render && (picture_wanted || (frame_no % 30) == 0);
    ++frame_no;
    agnes_set_skip_render(nes, !draw);
    if (!agnes_next_frame(nes)) {   /* the CPU met an instruction it cannot run (e.g. a "KIL" opcode) */
        static unsigned reported;
#ifdef ESP_PLATFORM
        if (!reported++) ESP_LOGW("nes", "NES_CPU_STOPPED");
#endif
    }
    if (draw) { picture_wanted = false; publish(); }
}

void nes_request_picture(void) { picture_wanted = true; }

void nes_buttons(uint8_t p)
{
    if (!nes) return;
    agnes_input_t in = {
        .a = p & 1, .b = (p & 2) != 0, .select = (p & 4) != 0, .start = (p & 8) != 0,
        .right = (p & 16) != 0, .left = (p & 32) != 0, .up = (p & 64) != 0, .down = (p & 128) != 0,
    };
    agnes_set_input(nes, &in, NULL);
}

void nes_set_lift(int l) { lift = l < 0 ? 0 : l > 16 ? 16 : l; build_shades(); }

const uint8_t *const volatile *nes_display_indices(void) { return &shown; }
const uint8_t *nes_shades(void) { return shade; }
const uint8_t *nes_lightness(void) { return light; }
const volatile uint32_t *nes_picture_counter(void) { return &counter; }

size_t nes_save_size(void) { return nes && battery ? 8192 : 0; }
bool nes_save_dirty(void)
{
    size_t n = 0;
    const uint8_t *ram = nes && battery ? agnes_prg_ram(nes, &n) : NULL;
    return ram && n == 8192 && memcmp(ram, save_seen, 8192) != 0;
}
void nes_save_clean(void)
{
    size_t n = 0;
    const uint8_t *ram = nes && battery ? agnes_prg_ram(nes, &n) : NULL;
    if (ram && n == 8192) memcpy(save_seen, ram, 8192);
}
bool nes_save_copy(uint8_t *dst, size_t size)
{
    size_t n = 0;
    const uint8_t *ram = nes && battery ? agnes_prg_ram(nes, &n) : NULL;
    if (!ram || size != n) return false;
    memcpy(dst, ram, n);
    return true;
}
bool nes_save_load(const uint8_t *src, size_t size)
{
    size_t n = 0;
    uint8_t *ram = nes && battery ? agnes_prg_ram(nes, &n) : NULL;
    if (!ram || size != n) return false;
    memcpy(ram, src, n);
    memcpy(save_seen, src, n);
    return true;
}

size_t nes_state_size(void) { return nes ? agnes_state_size() : 0; }
bool nes_state_copy(uint8_t *dst, size_t size)
{
    if (!nes || size != agnes_state_size()) return false;
    agnes_dump_state(nes, (agnes_state_t *)dst);
    return true;
}
bool nes_state_load(const uint8_t *src, size_t size)
{
    if (!nes || size != agnes_state_size()) return false;
    agnes_restore_state(nes, (const agnes_state_t *)src);
    publish();
    return true;
}
uint16_t nes_pc(void) { return 0; }

const uint8_t *nes_rom_header(void) { return nes ? rom_data : NULL; }
