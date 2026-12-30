#include "snes_core.h"
#include "snes9x.h"
#include "memmap.h"
#include "ppu.h"
#include "gfx.h"
#include "apu.h"
#include "soundux.h"
#include "display.h"
#include "cpuexec.h"
#include "snapshot.h"
#include "dsp.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#define SNES_ALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define SNES_FREE(p) heap_caps_free(p)
#include "esp_timer.h"
#define SNES_LOG(...) ESP_LOGI("snes", __VA_ARGS__)
#define SNES_NOW() esp_timer_get_time()
#else
#define SNES_ALLOC(n) calloc(1, (n))
#define SNES_FREE(p) free(p)
#define SNES_LOG(...) ((void)0)
#include <time.h>
static int64_t SNES_NOW(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
#endif

enum { ROWS = SNES_HEIGHT_EXTENDED, MARGIN = 16,
       W = 256, H = 240, TOP = 8, LINES = 224, PICTURE_EVERY = 6,   /* draw 1 frame in 6: the screen shows only ~5 pictures a second */
       PACKED_ROW = 40, GB_W = 160, GB_H = 144, SAVE_MAX = 0x10000 };

static bool running, memory_up, apu_up, sound_up, gfx_up;
static uint16_t *screen;                /* Snes9x draws RGB565 here (256 x 239) */
static void *screen_base;
static uint8_t *packed;                 /* 160x144 2-bit copy (shade 0 = white) */
static uint8_t *pictures[2];            /* double buffer of 256x240 brightness levels 0..63 */
static const uint8_t *volatile shown;
static volatile uint32_t counter;
static uint8_t shade[64];
static uint8_t light[64];   /* same brightness before the 4-shade split, 0..31 (finer greys) */
static unsigned frame_no;
static uint32_t joypad, joypad_base;
static uint8_t (*extra_source)(void);   /* X/Y/L/R from the touch screen */
static size_t save_bytes;               /* worked out from the cartridge header */
static uint8_t *save_seen;
bool S9xAPUOff;
static unsigned picture_every = PICTURE_EVERY;   /* now the fallback interval only */
static volatile bool picture_wanted = true;
/* Timing, logged every 300 frames as SNES_PROF (microseconds). */
static int64_t t_draw, t_skip, t_publish;
static unsigned n_draw, n_skip;

/* ---- frontend hooks Snes9x calls ---- */
/* Snes9x sprites can draw a few pixels before the first and after the last line,
 * so every buffer gets MARGIN spare lines on both sides. */
static void *sub_base, *z_base, *subz_base;
static void *padded(void **base, size_t pitch)
{
    *base = SNES_ALLOC(pitch * (ROWS + 2 * MARGIN));
    return *base ? (uint8_t *)*base + pitch * MARGIN : NULL;
}
bool S9xInitDisplay(void)
{
    GFX.Pitch = SNES_WIDTH * 2;
    GFX.ZPitch = SNES_WIDTH;
    GFX.Screen = (uint8_t *)screen;
    GFX.SubScreen = padded(&sub_base, GFX.Pitch);
    GFX.ZBuffer = padded(&z_base, GFX.ZPitch);
    GFX.SubZBuffer = padded(&subz_base, GFX.ZPitch);
    return GFX.Screen && GFX.SubScreen && GFX.ZBuffer && GFX.SubZBuffer;
}
void S9xDeinitDisplay(void)
{
    SNES_FREE(sub_base); SNES_FREE(z_base); SNES_FREE(subz_base);
    sub_base = z_base = subz_base = NULL;
    GFX.SubScreen = NULL; GFX.ZBuffer = GFX.SubZBuffer = NULL; GFX.Screen = NULL;
}
uint32_t S9xReadJoypad(int32_t port) { return port == 0 ? joypad : 0; }
bool S9xReadMousePosition(int32_t which, int32_t *x, int32_t *y, uint32_t *buttons) { return false; }
bool S9xReadSuperScopePosition(int32_t *x, int32_t *y, uint32_t *buttons) { return false; }
bool JustifierOffscreen(void) { return true; }
void JustifierButtons(uint32_t *justifiers) { (void)justifiers; }

/* ---- cartridge header ---- */
typedef struct { const uint8_t *h; bool hirom; } header_t;

static int header_score(const uint8_t *rom, size_t size, size_t at, bool hirom)
{
    if (at + 0x40 > size) return -100;
    const uint8_t *h = rom + at;
    int score = 0;
    const unsigned sum = h[0x1e] | h[0x1f] << 8, comp = h[0x1c] | h[0x1d] << 8;
    if ((sum ^ comp) == 0xffff) score += 4;
    const uint8_t map = h[0x15] & ~0x10;
    if (hirom ? (map == 0x21 || map == 0x25 || map == 0x22 || map == 0x23 || map == 0x2a) : (map == 0x20 || map == 0x22 || map == 0x23 || map == 0x2a)) score += 2;
    if (h[0x18] <= 8) score += 1;
    if (h[0x17] >= 7 && h[0x17] <= 13) score += 1;
    const unsigned reset = h[0x3c] | h[0x3d] << 8;
    if (reset >= 0x8000) score += 2;
    for (int i = 0; i < 21; ++i) if (h[i] < 0x20 || h[i] > 0x7e) { score -= 1; break; }
    return score;
}

static header_t find_header(const uint8_t *rom, size_t size)
{
    const size_t skip = (size & 0x7ff) == 512 ? 512 : 0;
    const int lo = header_score(rom, size, skip + 0x7fc0, false);
    const int hi = header_score(rom, size, skip + 0xffc0, true);
    header_t r = { NULL, false };
    if (lo < 0 && hi < 0) return r;
    r.hirom = hi > lo;
    r.h = rom + skip + (r.hirom ? 0xffc0 : 0x7fc0);
    return r;
}

const char *snes_rom_problem(const uint8_t *rom, size_t size)
{
    if (!rom || size < 0x8000 || size > SNES_MAX_ROM_BYTES) return "size";
    const header_t hd = find_header(rom, size);
    if (!hd.h) return "header";
    const uint8_t map = hd.h[0x15], chip = hd.h[0x16];
    if (chip == 0x13 || chip == 0x14 || chip == 0x15 || chip == 0x1a) return "Super FX";
    if (map == 0x23 || chip == 0x34 || chip == 0x35) return "SA-1";
    if (chip == 0x43 || chip == 0x45) return "S-DD1";
    if (chip == 0xf5 || chip == 0xf9) return "SPC7110";
    return NULL;
}

bool snes_validate_rom(const uint8_t *rom, size_t size) { return snes_rom_problem(rom, size) == NULL; }

size_t snes_rom_save_size(const uint8_t *rom, size_t size)
{
    if (!snes_validate_rom(rom, size)) return 0;
    unsigned n = find_header(rom, size).h[0x18];
    if (!n) return 0;
    if (n > 5) n = 5;                          /* Snes9x keeps at most 32 KB */
    return (size_t)(1u << (n + 3)) * 128u;     /* 2 KB, 4 KB, ... 32 KB */
}

/* ---- picture ----
 * Each pixel's brightness (0..62) becomes one of the screen's 4 shades through shade[].
 * NORMAL: fixed split. AUTO (default): every picture, the darkest and brightest 2 % of
 * the scene are found and, when the scene does not use the full range, that range is
 * spread over the 4 shades (a little: at most from 16..46 to the full 0..62), so dull
 * scenes get real blacks and whites. The range moves a third
 * of the way each picture, so a scene change does not make the screen flicker.
 * SNES ignores GBC LIGHT (it made SNES games pale). */
static bool auto_contrast = true;
static int snes_light;   /* SNES BRIGHTNESS 0..16: lifts mid-tones (0 = as the game draws them) */
static int lift_t(int t) { t += snes_light * t * (31 - t) / 248; return t > 31 ? 31 : t; }
static int range_lo = 0, range_hi = 62 << 8;   /* Q8 brightness levels */
static bool range_set;

static void shades_for_range(int lo_q8, int hi_q8)
{
    const int span = hi_q8 - lo_q8 > 0 ? hi_q8 - lo_q8 : 1;
    for (unsigned i = 0; i < 64; ++i) {
        int t = (((int)i << 8) - lo_q8) * 32 / span;   /* 0..31 within the scene's range */
        if (t < 0) t = 0;
        if (t > 31) t = 31;
        t = lift_t(t);
        light[i] = (uint8_t)t;
        shade[i] = (uint8_t)(t >= 24 ? 0 : t >= 16 ? 1 : t >= 8 ? 2 : 3);
    }
}

static void build_shades(void)
{
    if (auto_contrast && range_set) { shades_for_range(range_lo, range_hi); return; }
    for (unsigned i = 0; i < 64; ++i) {
        const int y = lift_t((int)i / 2);   /* 0..31 */
        light[i] = (uint8_t)y;
        shade[i] = (uint8_t)(y >= 24 ? 0 : y >= 15 ? 1 : y >= 7 ? 2 : 3);
    }
}

static void adapt_range(const uint32_t hist[64], uint32_t total)
{
    uint32_t cum = 0; int lo = 0, hi = 62;
    const uint32_t cut = total / 50;   /* 2 % */
    for (int i = 0; i < 64; ++i) { cum += hist[i]; if (cum > cut) { lo = i; break; } }
    cum = 0;
    for (int i = 63; i >= 0; --i) { cum += hist[i]; if (cum > cut) { hi = i; break; } }
    /* Only stretch a dull scene, never squash a normal one: a big plain area (a grey
     * background) must stay grey, so the range always covers at least 16..46. */
    if (lo > 16) lo = 16;
    if (hi < 46) hi = 46;
    if (!range_set) { range_lo = lo << 8; range_hi = hi << 8; range_set = true; }
    else { range_lo += ((lo << 8) - range_lo) / 3; range_hi += ((hi << 8) - range_hi) / 3; }
    shades_for_range(range_lo, range_hi);
}

void snes_set_auto_contrast(bool on) { auto_contrast = on; range_set = false; build_shades(); }
void snes_set_brightness(int level) { snes_light = level < 0 ? 0 : level > 16 ? 16 : level; build_shades(); }

/* Brightness 0..62 from RGB565 = r*154 + g*150 + b*58 (>> 8), as three small tables. */
static uint16_t lum_r[32], lum_g[64], lum_b[32];
static void build_lum(void)
{
    for (unsigned i = 0; i < 32; ++i) { lum_r[i] = (uint16_t)(i * 154); lum_b[i] = (uint16_t)(i * 58); }
    for (unsigned i = 0; i < 64; ++i) lum_g[i] = (uint16_t)(i * 150);
}

static void publish(void)
{
    uint8_t *dst = (shown == pictures[0]) ? pictures[1] : pictures[0];
    const unsigned first = (PPU.ScreenHeight == SNES_HEIGHT_EXTENDED) ? 7 : 0;   /* 239-line games: middle 224 */
    uint32_t hist[64] = {0};
    for (unsigned y = 0; y < LINES; ++y) {
        const uint16_t *src = screen + (first + y) * SNES_WIDTH;
        uint8_t *out = dst + (TOP + y) * W;
        const uint32_t *pair = (const uint32_t *)src;   /* two pixels per read */
        uint16_t *out2 = (uint16_t *)out;
        for (unsigned x = 0; x < W / 2; ++x) {
            const uint32_t p = pair[x];
            const unsigned a = lum_r[(p >> 11) & 31] + lum_g[(p >> 5) & 63] + lum_b[p & 31];
            const unsigned b = lum_r[(p >> 27) & 31] + lum_g[(p >> 21) & 63] + lum_b[(p >> 16) & 31];
            out2[x] = (uint16_t)((a >> 8) | (b >> 8) << 8);
            ++hist[a >> 8]; ++hist[b >> 8];
        }
    }
    if (auto_contrast) adapt_range(hist, W * LINES);
    shown = dst;
    ++counter;
    for (unsigned y = 0; y < GB_H; ++y) {
        uint8_t *row = packed + y * PACKED_ROW;
        memset(row, 0, PACKED_ROW);
        const uint8_t *line = dst + (TOP + y * LINES / GB_H) * W;
        for (unsigned x = 0; x < GB_W; ++x)
            row[x / 4] |= (uint8_t)(shade[line[x * W / GB_W] & 63] << ((x & 3) * 2));
    }
}

/* ---- life cycle ---- */
/* Snes9x makes many small allocations, and small malloc()s go to internal RAM first,
 * so a SNES game used to leave only ~4 KB: then the memory card (and Wi-Fi) could
 * not start. Hold back RESERVE_KB of internal RAM while the core allocates, so its
 * buffers spill to PSRAM instead, and release it afterwards. */
#define SNES_RESERVE_KB 24
static void *reserve_chunks[SNES_RESERVE_KB / 4];
static void reserve_internal(bool on)
{
#ifdef ESP_PLATFORM
    for (unsigned i = 0; i < SNES_RESERVE_KB / 4; ++i) {
        if (on && !reserve_chunks[i]) reserve_chunks[i] = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        else if (!on) { heap_caps_free(reserve_chunks[i]); reserve_chunks[i] = NULL; }
    }
#endif
}

static bool snes_init_inner(uint8_t *rom, size_t size, uint8_t *packed_frame);
bool snes_init(uint8_t *rom, size_t size, uint8_t *packed_frame)
{
    snes_shutdown();
#ifdef ESP_PLATFORM
    const unsigned before = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
#endif
    reserve_internal(true);
    const bool ok = snes_init_inner(rom, size, packed_frame);
    reserve_internal(false);
#ifdef ESP_PLATFORM
    SNES_LOG("SNES_RAM_KEPT,internal_before,%u,after,%u,largest,%u", before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#endif
    return ok;
}

static bool snes_init_inner(uint8_t *rom, size_t size, uint8_t *packed_frame)
{
    if (!snes_validate_rom(rom, size) || !packed_frame) return false;
    memset(&Settings, 0, sizeof(Settings));
    Settings.CyclesPercentage = 100;
    Settings.H_Max = SNES_CYCLES_PER_SCANLINE;
    Settings.FrameTimePAL = 20000;
    Settings.FrameTimeNTSC = 16667;
    Settings.ControllerOption = SNES_JOYPAD;
    Settings.HBlankStart = (256 * Settings.H_Max) / SNES_HCOUNTER_MAX;
    Settings.SoundPlaybackRate = 32000;
    Settings.SoundInputRate = 32000;
    Settings.DisableSoundEcho = true;
    Settings.InterpolatedSound = false;

    screen = padded(&screen_base, SNES_WIDTH * 2);
    pictures[0] = SNES_ALLOC(W * H);
    pictures[1] = SNES_ALLOC(W * H);
    save_seen = SNES_ALLOC(SAVE_MAX);
    if (!screen || !pictures[0] || !pictures[1] || !save_seen) goto fail;
    memset(pictures[0], 63, W * H); memset(pictures[1], 63, W * H);   /* white borders */

    S9xExternalROM = true;
    if (!S9xInitDisplay()) goto fail;
    if (!(memory_up = S9xInitMemory())) goto fail;
    if (!(apu_up = S9xInitAPU())) goto fail;
    if (!(sound_up = S9xInitSound(0, 0))) goto fail;
    if (!(gfx_up = S9xInitGFX())) goto fail;
    Memory.ROM = rom;
    Memory.ROM_Offset = 0;
    Memory.ROM_AllocSize = size;
    memset(rom + size, 0, SNES_ROM_SPARE);
    if (!LoadROM(NULL)) goto fail;
    S9xSetPlaybackRate(Settings.SoundPlaybackRate);

    save_bytes = snes_rom_save_size(rom, size);
    if (save_bytes) memcpy(save_seen, Memory.SRAM, save_bytes);
    packed = packed_frame;
    memset(packed, 0, PACKED_ROW * GB_H);
    shown = pictures[0];
    frame_no = 0; counter = 0; joypad = joypad_base = 0; picture_every = PICTURE_EVERY; S9xAPUOff = false; picture_wanted = true;
    t_draw = t_skip = t_publish = 0; n_draw = n_skip = 0;
    range_set = false;
    build_shades();
    build_lum();
    running = true;
    SNES_LOG("SNES_READY,name,%s,%s,rom_kb,%u,sram_kb,%u,chip,%02x,fps,%u",
             Memory.ROMName, Memory.HiROM ? "hirom" : "lorom", (unsigned)(Memory.CalculatedSize / 1024),
             (unsigned)(save_bytes / 1024), Memory.ROMType, (unsigned)Memory.ROMFramesPerSecond);
#ifdef ESP_PLATFORM
    SNES_LOG("SNES_RAM,internal_free,%u,internal_largest,%u,psram_free,%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#endif
    return true;
fail:
    SNES_LOG("SNES_INIT_FAILED");
    snes_shutdown();
    return false;
}

void snes_shutdown(void)
{
    running = false;
    shown = NULL;
    if (gfx_up) S9xDeinitGFX();
    if (sound_up) S9xDeinitSound();
    if (apu_up) S9xDeinitAPU();
    if (memory_up) S9xDeinitDSP();
    if (memory_up) S9xDeinitMemory();   /* leaves the frontend's ROM alone */
    gfx_up = apu_up = sound_up = memory_up = false;
    if (sub_base || z_base || subz_base) S9xDeinitDisplay();
    SNES_FREE(screen_base); screen_base = NULL; screen = NULL;
    SNES_FREE(pictures[0]); SNES_FREE(pictures[1]); pictures[0] = pictures[1] = NULL;
    SNES_FREE(save_seen); save_seen = NULL;
    packed = NULL;
    save_bytes = 0;
}

static void update_joypad(void);

void snes_frame(bool skip_render)
{
    if (!running) return;
    /* Draw when the screen asks (as it starts showing the previous picture), else every
     * 30th frame as a fallback. The screen no longer waits for the emulator's timer. */
    const bool draw = !skip_render && (picture_wanted || (frame_no % 30) == 0);
    ++frame_no;
    IPPU.RenderThisFrame = draw;
    GFX.Screen = (uint8_t *)screen;
    update_joypad();
    const int64_t t0 = SNES_NOW();
    S9xMainLoop();
    const int64_t t1 = SNES_NOW();
    if (draw) { picture_wanted = false; publish(); t_publish += SNES_NOW() - t1; t_draw += t1 - t0; ++n_draw; }
    else { t_skip += t1 - t0; ++n_skip; }
    if (n_draw + n_skip >= 300) {
        SNES_LOG("SNES_PROF,draw_us,%u,skip_us,%u,publish_us,%u,frames,%u,drawn,%u,every,%u,apu,%d",
                 n_draw ? (unsigned)(t_draw / n_draw) : 0, n_skip ? (unsigned)(t_skip / n_skip) : 0,
                 n_draw ? (unsigned)(t_publish / n_draw) : 0, n_draw + n_skip, n_draw, picture_every,
                 (int)!S9xAPUOff);
        t_draw = t_skip = t_publish = 0; n_draw = n_skip = 0;
    }
}

/* Test switches ("rc snes every N", "rc snes apu 0/1") to see where the time goes. */
void snes_debug_set(const char *knob, int value)
{
    if (!running) return;
    if (!strcmp(knob, "every") && value >= 1 && value <= 60) picture_every = (unsigned)value;
    else if (!strcmp(knob, "apu")) { S9xAPUOff = value == 0; APU.Cycles = CPU.Cycles; }
    SNES_LOG("SNES_DEBUG,%s,%d", knob, value);
}

void snes_buttons(uint8_t p)
{
    uint32_t j = 0;
    if (p & 1) j |= SNES_A_MASK;
    if (p & 2) j |= SNES_B_MASK;
    if (p & 4) j |= SNES_SELECT_MASK;
    if (p & 8) j |= SNES_START_MASK;
    if (p & 16) j |= SNES_RIGHT_MASK;
    if (p & 32) j |= SNES_LEFT_MASK;
    if (p & 64) j |= SNES_UP_MASK;
    if (p & 128) j |= SNES_DOWN_MASK;
    joypad_base = j;
    joypad = j;
}

void snes_set_extra_source(uint8_t (*source)(void)) { extra_source = source; }
void snes_request_picture(void) { picture_wanted = true; }

static void update_joypad(void)
{
    uint32_t j = joypad_base;
    const uint8_t e = extra_source ? extra_source() : 0;
    if (e & SNES_EXTRA_X) j |= SNES_X_MASK;
    if (e & SNES_EXTRA_Y) j |= SNES_Y_MASK;
    if (e & SNES_EXTRA_L) j |= SNES_TL_MASK;
    if (e & SNES_EXTRA_R) j |= SNES_TR_MASK;
    joypad = j;
}

void snes_set_lift(int l) { (void)l; }   /* GBC LIGHT does not apply to SNES games */
const uint8_t *const volatile *snes_display_indices(void) { return &shown; }
const uint8_t *snes_shades(void) { return shade; }
const uint8_t *snes_lightness(void) { return light; }
const volatile uint32_t *snes_picture_counter(void) { return &counter; }

/* ---- battery saves ---- */
size_t snes_save_size(void) { return running ? save_bytes : 0; }
bool snes_save_dirty(void) { return running && save_bytes && memcmp(Memory.SRAM, save_seen, save_bytes) != 0; }
void snes_save_clean(void) { if (running && save_bytes) memcpy(save_seen, Memory.SRAM, save_bytes); }
bool snes_save_copy(uint8_t *dst, size_t size)
{
    if (!running || !save_bytes || size != save_bytes) return false;
    memcpy(dst, Memory.SRAM, size);
    return true;
}
bool snes_save_load(const uint8_t *src, size_t size)
{
    if (!running || !save_bytes || size != save_bytes) return false;
    memcpy(Memory.SRAM, src, size);
    memcpy(save_seen, src, size);
    return true;
}

/* ---- checkpoints ----
 * A raw Snes9x snapshot is 365 KB, mostly empty memory, and took ~6 s to write.
 * Packed format: "SNZ1", raw size (4 bytes), then each snapshot block run-length
 * coded: a byte 0..127 = that many + 1 plain bytes follow; 128..255 = the next byte
 * repeated (value - 128 + 3) times. Every packed checkpoint is unpacked and compared
 * with the live memory before it is used; on any mismatch the raw snapshot is kept.
 * Old raw checkpoints still load. */
static const uint8_t PACK_MAGIC[4] = {'S', 'N', 'Z', '1'};
enum { PACK_HEAD = 8 };

static size_t rle_pack(const uint8_t *src, size_t n, uint8_t *out, size_t cap)
{
    size_t o = 0, i = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && run < 130 && src[i + run] == src[i]) ++run;
        if (run >= 3) {
            if (o + 2 > cap) return 0;
            out[o++] = (uint8_t)(128 + run - 3); out[o++] = src[i];
            i += run;
            continue;
        }
        size_t lit = 0;   /* plain bytes until the next run of 3 or more */
        while (i + lit < n && lit < 128) {
            const size_t j = i + lit;
            if (j + 2 < n && src[j] == src[j + 1] && src[j] == src[j + 2]) break;
            ++lit;
        }
        if (o + 1 + lit > cap) return 0;
        out[o++] = (uint8_t)(lit - 1);
        memcpy(out + o, src + i, lit);
        o += lit; i += lit;
    }
    return o;
}

/* Unpacks exactly n bytes into dst (or, with compare set, checks them against dst).
 * Returns the packed bytes used, 0 on any error or difference. */
static size_t rle_unpack(const uint8_t *in, size_t avail, uint8_t *dst, size_t n, bool compare)
{
    size_t o = 0, i = 0;
    while (o < n) {
        if (i >= avail) return 0;
        const uint8_t c = in[i++];
        if (c < 128) {
            const size_t lit = (size_t)c + 1;
            if (i + lit > avail || o + lit > n) return 0;
            if (compare ? memcmp(dst + o, in + i, lit) != 0 : (memcpy(dst + o, in + i, lit), false)) return 0;
            i += lit; o += lit;
        } else {
            const size_t run = (size_t)c - 128 + 3;
            if (i >= avail || o + run > n) return 0;
            const uint8_t v = in[i++];
            if (compare) { for (size_t k = 0; k < run; ++k) if (dst[o + k] != v) return 0; }
            else memset(dst + o, v, run);
            o += run;
        }
    }
    return i;
}

static int64_t t_pack_us;

static size_t state_pack(uint8_t *dst, size_t cap)
{
    const int64_t t0 = SNES_NOW();
    uint8_t *ptr[S9X_STATE_SECTIONS]; size_t len[S9X_STATE_SECTIONS];
    const int n = S9xStateSections(ptr, len);
    if (cap < PACK_HEAD) return 0;
    size_t o = PACK_HEAD;
    for (int k = 0; k < n; ++k) {
        const size_t used = rle_pack(ptr[k], len[k], dst + o, cap - o);
        if (!used) return 0;
        o += used;
    }
    /* Check: unpacking gives back the live memory exactly. */
    size_t at = PACK_HEAD;
    for (int k = 0; k < n; ++k) {
        const size_t used = rle_unpack(dst + at, o - at, ptr[k], len[k], true);
        if (!used) return 0;
        at += used;
    }
    if (at != o) return 0;
    memcpy(dst, PACK_MAGIC, 4);
    const uint32_t raw = (uint32_t)S9xStateSize();
    dst[4] = (uint8_t)raw; dst[5] = (uint8_t)(raw >> 8); dst[6] = (uint8_t)(raw >> 16); dst[7] = (uint8_t)(raw >> 24);
    t_pack_us = SNES_NOW() - t0;
    return o;
}

static bool state_unpack(const uint8_t *src, size_t size)
{
    if (size < PACK_HEAD || memcmp(src, PACK_MAGIC, 4)) return false;
    const uint32_t raw = (uint32_t)src[4] | (uint32_t)src[5] << 8 | (uint32_t)src[6] << 16 | (uint32_t)src[7] << 24;
    if (raw != S9xStateSize()) return false;
    uint8_t *ptr[S9X_STATE_SECTIONS]; size_t len[S9X_STATE_SECTIONS];
    S9xStateSections(ptr, len);
    /* First pass: the whole stream must decode and the header must match, before
     * anything in the emulator is touched. Block 0 (header) is compared, the rest
     * only counted. */
    size_t at = PACK_HEAD;
    for (int k = 0; k < S9X_STATE_SECTIONS; ++k) {
        size_t o = 0;
        while (o < len[k]) {
            if (at >= size) return false;
            const uint8_t c = src[at++];
            const size_t step = c < 128 ? (size_t)c + 1 : (size_t)c - 128 + 3;
            if (o + step > len[k]) return false;
            if (c < 128) { if (at + step > size) return false; at += step; } else { if (at >= size) return false; ++at; }
            o += step;
        }
        if (k == 0 && !rle_unpack(src + PACK_HEAD, size - PACK_HEAD, ptr[0], len[0], true)) return false;
    }
    if (at != size) return false;
    S9xLoadStateBegin();
    S9xStateSections(ptr, len);   /* now with the kept sound RAM pointer */
    at = PACK_HEAD + rle_unpack(src + PACK_HEAD, size - PACK_HEAD, ptr[0], len[0], true);
    for (int k = 1; k < S9X_STATE_SECTIONS; ++k) {
        const size_t used = rle_unpack(src + at, size - at, ptr[k], len[k], false);
        if (!used) return false;   /* cannot happen after the first pass */
        at += used;
    }
    S9xLoadStateFinish();
    return true;
}

/* Room for a packed checkpoint in the worst case (also fits an old raw one). */
size_t snes_state_size(void) { return running ? S9xStateSize() + S9xStateSize() / 64 + 64 : 0; }

size_t snes_state_pack(uint8_t *dst, size_t cap)
{
    if (!running || !dst) return 0;
    size_t used = state_pack(dst, cap);
    if (!used) {   /* should not happen; fall back to the plain snapshot */
        SNES_LOG("SNES_STATE_PACK_FAILED");
        if (cap < S9xStateSize() || !S9xSaveStateMem(dst)) return 0;
        used = S9xStateSize();
    } else SNES_LOG("SNES_STATE_PACKED,bytes,%u,raw,%u,us,%u", (unsigned)used, (unsigned)S9xStateSize(), (unsigned)t_pack_us);
    return used;
}

bool snes_state_copy(uint8_t *dst, size_t size) { return snes_state_pack(dst, size) != 0; }

bool snes_state_load(const uint8_t *src, size_t size)
{
    if (!running || !src) return false;
    bool ok;
    if (size >= PACK_HEAD && !memcmp(src, PACK_MAGIC, 4)) ok = state_unpack(src, size);
    else ok = size == S9xStateSize() && S9xLoadStateMem(src);   /* older raw checkpoint */
    if (!ok) return false;
    if (save_bytes) memcpy(save_seen, Memory.SRAM, save_bytes);
    /* Draw one frame now, so the screen's first full redraw shows the restored game
     * instead of a stale picture that quick updates then only fade in. */
    IPPU.RenderThisFrame = true;
    GFX.Screen = (uint8_t *)screen;
    update_joypad();
    S9xMainLoop();
    publish();
    return true;
}
uint32_t snes_pc(void) { return running ? ((uint32_t)ICPU.Registers.PB << 16) | ICPU.Registers.PC : 0; }
