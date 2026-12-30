#ifdef ESP_PLATFORM
#include "esp_log.h"
#else
#define ESP_LOGI(...) ((void)0)
#endif
#include <time.h>
#include <stdio.h>
#include "gb_emulator.h"
#include "gg_core.h"
#include "nes_core.h"
#include "snes_core.h"
#include <setjmp.h>
#include <string.h>
#include <stdlib.h>
#define PGB_CGB 0
#define ENABLE_SOUND 1
#ifndef MINIGB_APU_AUDIO_FORMAT_S16SYS
#define MINIGB_APU_AUDIO_FORMAT_S16SYS
#endif
#define ENABLE_LCD 1
#define PGB_IMPL
#include "vendor/peanut_gb.h"
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

int preferences_cgb_speed, preferences_ppu_timing, audio_enabled;
static gb_s machine;
static struct minigb_apu_ctx apu;
static int16_t stereo[AUDIO_SAMPLES_TOTAL];
static int16_t pending_audio[AUDIO_SAMPLES];
static bool pending_audio_ready;
static size_t pending_audio_count;
static uint32_t sample_phase;

uint8_t audio_read(audio_data *audio, uint16_t addr)
{
    (void)audio;
    return minigb_apu_audio_read(&apu, addr);
}
void audio_write(audio_data *audio, uint16_t addr, uint8_t value)
{
    (void)audio;
    minigb_apu_audio_write(&apu, addr, value);
}

/* Heap-allocated per game so the memory is free outside gameplay. */
static uint8_t *wram, *vram, *lcd;
static uint8_t *cart_ram;
static size_t cart_ram_size;
static int error_code;
static gb_emulator_diagnostics_t diagnostics;
static bool ready, guard_active;
/* Sticky: Game Gear support. pending = what the next load is for; active = what runs now. */
static int pending_sys, active_sys;
void gb_emulator_select_system(int system) { pending_sys = system; }
int gb_emulator_active_system(void) { return active_sys; }
#define GG_ACTIVE (active_sys == GB_SYSTEM_GAMEGEAR)
#define NES_ACTIVE (active_sys == GB_SYSTEM_NES)
#define SNES_ACTIVE (active_sys == GB_SYSTEM_SNES)
/* MBC3 real-time clock (Pokemon Gold/Silver/Crystal): the clock runs while the
 * game runs (one tick per 60 frames) and is kept at the end of the .sav file. */
enum { RTC_SAVE_BYTES = 16 };
static bool has_rtc;
static unsigned rtc_frames;
/* Sticky: the cart clock follows the wall clock when the Sticky knows the time
 * (set from the phone page; it survives sleep). Otherwise it counts frames. */
static uint32_t rtc_wall_last;
static uint32_t wall_now(void)
{
    const time_t t = time(NULL);
    return t > 1700000000 ? (uint32_t)t : 0;
}
static void rtc_sync(void)
{
    const uint32_t now = wall_now();
    if (!now) return;
    if (rtc_wall_last && now > rtc_wall_last) gb_catch_up_rtc_direct(&machine, now - rtc_wall_last);
    rtc_wall_last = now;
}
static bool rom_has_rtc(const uint8_t *rom) { return rom[0x147] == 0x0f || rom[0x147] == 0x10; }
static jmp_buf error_guard;

#ifdef ESP_PLATFORM
static void *caps_alloc(size_t size, bool zero, uint32_t caps)
{
    return zero ? heap_caps_calloc(1, size, caps | MALLOC_CAP_8BIT) :
                  heap_caps_malloc(size, caps | MALLOC_CAP_8BIT);
}
#endif

static void *large_alloc(size_t size, bool zero)
{
#ifdef ESP_PLATFORM
    return caps_alloc(size, zero, MALLOC_CAP_SPIRAM);
#else
    return zero ? calloc(1, size) : malloc(size);
#endif
}

static void *graphics_alloc(size_t size)
{
#if defined(ESP_PLATFORM) && defined(CONFIG_GAMEBOY_GRAPHICS_INTERNAL_RAM)
    void *memory = caps_alloc(size, false, MALLOC_CAP_INTERNAL);
    return memory ? memory : caps_alloc(size, false, MALLOC_CAP_SPIRAM);
#else
    return large_alloc(size, false);
#endif
}

static bool unused_dmg_io(uint16_t address)
{
    /* Returning from the core's callback makes its fallback ignore writes and read FF.
     * Deliberately not a blanket FF00-FF7F pass, which would hide real errors. */
    return address == 0xff03 || (address >= 0xff08 && address <= 0xff0e) ||
           address == 0xff4e || (address >= 0xff60 && address <= 0xff67) ||
           (address >= 0xff6d && address <= 0xff6f) || address == 0xff71 ||
           (address >= 0xff78 && address <= 0xff7f);
}

static void core_error(gb_s *gb, enum gb_error_e error, uint16_t address)
{
    if ((error == GB_INVALID_READ || error == GB_INVALID_WRITE) && unused_dmg_io(address)) {
        if (!diagnostics.ignored_io_reads && !diagnostics.ignored_io_writes) {
            diagnostics.first_ignored_io_address = address;
            diagnostics.first_ignored_io_pc = gb->cpu_reg.pc;
        }
        uint32_t *count = error == GB_INVALID_READ ? &diagnostics.ignored_io_reads :
                                                   &diagnostics.ignored_io_writes;
        if (*count != UINT32_MAX) ++*count;
        return;
    }
    error_code = (int)error + 1;
    diagnostics.error_argument = address;
    diagnostics.error_pc = gb->cpu_reg.pc;
    ready = false;
    if (guard_active) longjmp(error_guard, 1);
}
void __gb_on_breakpoint(gb_s *gb, int number)
{
    (void)gb; (void)number;
    core_error(gb, GB_UNKNOWN_ERROR, 0);
}

bool gb_emulator_validate_rom(const uint8_t *rom, size_t size)
{
    if (pending_sys == GB_SYSTEM_GAMEGEAR) return gg_validate_rom(rom, size);
    if (pending_sys == GB_SYSTEM_NES) return nes_validate_rom(rom, size);
    if (pending_sys == GB_SYSTEM_SNES) return snes_validate_rom(rom, size);
    if (!rom || size < 32768 || size > GB_MAX_ROM_BYTES || rom[0x148] > 7 ||
        size != (32768u << rom[0x148]) || rom[0x149] > 5 || rom[0x149] == 1) return false;
    bool ram;
    /* Rumble (0x1c-0x1e) mappers are deliberately absent. */
    switch (rom[0x147]) {
    case 0: if (size != 32768) return false; ram = false; break;
    case 8: case 9: if (size != 32768) return false; ram = true; break;
    case 1: case 0x0f: case 0x11: case 0x19: ram = false; break;
    case 0x10: ram = true; break;
    case 2: case 3: case 0x12: case 0x13: case 0x1a: case 0x1b: ram = true; break;
    case 5: case 6: if (size > 262144) return false; ram = false; break;
    default: return false;
    }
    if (ram != (rom[0x149] != 0)) return false;
    if (rom[0x147] < 0x19 && rom[0x149] > 3) return false;
    uint8_t checksum = 0;
    for (unsigned i = 0x134; i <= 0x14c; ++i) checksum = checksum - rom[i] - 1;
    return checksum == rom[0x14d];
}

size_t gb_emulator_rom_save_size(const uint8_t *rom, size_t size)
{
    if (pending_sys == GB_SYSTEM_GAMEGEAR) return gg_validate_rom(rom, size) ? gg_save_size() : 0;
    if (pending_sys == GB_SYSTEM_NES) return nes_rom_save_size(rom, size);
    if (pending_sys == GB_SYSTEM_SNES) return snes_rom_save_size(rom, size);
    if (!gb_emulator_validate_rom(rom, size) || !gb_get_rom_uses_battery((uint8_t *)rom)) return 0;
    if (rom[0x147] == 6) return 512;
    static const size_t sizes[] = {0, 2048, 8192, 32768, 131072, 65536};
    return sizes[rom[0x149]] + (rom_has_rtc(rom) ? RTC_SAVE_BYTES : 0);
}

bool gb_emulator_init(const uint8_t *rom, size_t size)
{
    if (pending_sys != GB_SYSTEM_GAMEBOY) {   /* Game Gear, NES or SNES */
        if (active_sys == GB_SYSTEM_GAMEBOY && ready) { ready = false; memset(&machine, 0, sizeof(machine)); }
        if (GG_ACTIVE) gg_shutdown();
        if (NES_ACTIVE) nes_shutdown();
        if (SNES_ACTIVE) snes_shutdown();
        free(cart_ram); cart_ram = NULL; cart_ram_size = 0;
        if (!lcd) lcd = graphics_alloc(GB_PACKED_BYTES);
        active_sys = pending_sys;
        ready = lcd && (pending_sys == GB_SYSTEM_NES ? nes_init(rom, size, lcd) :
                        pending_sys == GB_SYSTEM_SNES ? snes_init((uint8_t *)rom, size, lcd) : gg_init(rom, size, lcd));
        error_code = ready ? 0 : -1;
        return ready;
    }
    if (GG_ACTIVE) gg_shutdown();
    if (NES_ACTIVE) nes_shutdown();
    if (SNES_ACTIVE) snes_shutdown();
    active_sys = GB_SYSTEM_GAMEBOY;
    ready = false; error_code = 0;
    memset(&diagnostics, 0, sizeof(diagnostics));
    free(cart_ram); cart_ram = NULL; cart_ram_size = 0;
    if (!gb_emulator_validate_rom(rom, size)) { error_code = -1; return false; }
    if (!wram) wram = graphics_alloc(WRAM_SIZE_CGB);
    if (!vram) vram = graphics_alloc(VRAM_SIZE_CGB);
    if (!lcd) lcd = graphics_alloc(GB_PACKED_BYTES);
    if (!wram || !vram || !lcd) {
        free(wram); free(vram); free(lcd);
        wram = vram = lcd = NULL;
        error_code = -2; return false;
    }
    memset(&machine, 0, sizeof(machine));
    minigb_apu_audio_init(&apu);
    pending_audio_ready = false;
    pending_audio_count = 0;
    sample_phase = 0;
    memset(wram, 0, WRAM_SIZE_CGB); memset(vram, 0, VRAM_SIZE_CGB);
    memset(lcd, 0, GB_PACKED_BYTES);
    enum gb_init_error_e result = gb_init(&machine, wram, vram, lcd, (uint8_t *)rom,
                                         size, core_error, NULL, rom[0x143] == 0xC0);
    /* Game Boy Color: only Colour-only carts (0x143 = 0xC0) run in CGB mode. Dual-mode carts
     * keep running as Game Boy, so their existing saves and checkpoints stay valid. */
    if (result != GB_INIT_NO_ERROR && result != GB_INIT_NO_ERROR_BUT_REQUIRES_CGB) {
        error_code = -3; return false;
    }
    gb_reset(&machine, machine.is_cgb_mode);   /* CGB boot state (A = 0x11) so Colour-only games detect the hardware */
    machine.audio.audio_mem = apu.audio_mem;
    cart_ram_size = gb_get_save_size(&machine);
    if (cart_ram_size) {
        cart_ram = large_alloc(cart_ram_size, true);
        if (!cart_ram) { error_code = -4; cart_ram_size = 0; return false; }
        machine.gb_cart_ram = cart_ram;
        machine.gb_cart_ram_size = cart_ram_size;
        __gb_update_map_pointers(&machine);
    }
    gb_init_lcd(&machine);
    has_rtc = rom_has_rtc(rom); rtc_frames = 0; rtc_wall_last = wall_now();
    machine.direct.joypad = 0xff;
    ready = true;
    return true;
}
/* Screen -> emulator: a new picture is wanted (NES/SNES draw only on request). */
void gb_emulator_request_picture(void)
{
    if (NES_ACTIVE) nes_request_picture();
    else if (SNES_ACTIVE) snes_request_picture();
}

bool gb_emulator_frame(bool skip_render)
{
    if (GG_ACTIVE) { if (!ready) return false; gg_frame(skip_render); return true; }
    if (NES_ACTIVE) { if (!ready) return false; nes_frame(skip_render); return true; }
    if (SNES_ACTIVE) { if (!ready) return false; snes_frame(skip_render); return true; }
    if (!ready) return false;
    if (setjmp(error_guard)) { guard_active = false; return false; }
    guard_active = true;
    machine.direct.frame_skip = skip_render;
    if (machine.is_cgb_mode) gb_run_frame__cgb(&machine);
    else gb_run_frame__dmg(&machine);
    if (has_rtc && ++rtc_frames >= 60) {
        rtc_frames = 0;
        if (wall_now()) rtc_sync(); else gb_catch_up_rtc_direct(&machine, 1);
    }
    machine.direct.frame_skip = false;
    guard_active = false;
    sample_phase += 32000u * GB_FRAME_CYCLES;
    pending_audio_count = sample_phase / GB_CLOCK_HZ;
    sample_phase %= GB_CLOCK_HZ;
    minigb_apu_audio_callback(&apu, stereo, pending_audio_count);
    for (size_t i = 0; i < pending_audio_count; ++i) {
        pending_audio[i] = (int16_t)(((int32_t)stereo[2*i] + stereo[2*i+1]) / 2);
    }
    pending_audio_ready = true;
    return ready;
}
const uint8_t *gb_emulator_pixels(void) { return lcd; }
void gb_emulator_buttons(uint8_t pressed) { if (SNES_ACTIVE) snes_buttons(pressed); else if (NES_ACTIVE) nes_buttons(pressed); else if (GG_ACTIVE) gg_buttons(pressed); else machine.direct.joypad = (uint8_t)~pressed; }
uint8_t gb_emulator_demo_counter(void) { return !GG_ACTIVE && !NES_ACTIVE && !SNES_ACTIVE && wram ? wram[0] : 0; }
int gb_emulator_error(void) { return error_code; }
gb_emulator_diagnostics_t gb_emulator_diagnostics(void)
{
    gb_emulator_diagnostics_t result = diagnostics;
    result.error = error_code;
    return result;
}
void gb_emulator_shutdown(void)
{
    if (GG_ACTIVE) gg_shutdown();
    if (NES_ACTIVE) nes_shutdown();
    if (SNES_ACTIVE) snes_shutdown();
    active_sys = GB_SYSTEM_GAMEBOY;
    ready = false;
    guard_active = false;
    free(cart_ram);
    cart_ram = NULL;
    cart_ram_size = 0;
    free(wram); free(vram); free(lcd);
    wram = vram = lcd = NULL;
    pending_audio_ready = false;
    pending_audio_count = 0;
    memset(&machine, 0, sizeof(machine));
}
size_t gb_emulator_save_size(void)
{
    if (GG_ACTIVE) return ready ? gg_save_size() : 0;
    if (NES_ACTIVE) return ready ? nes_save_size() : 0;
    if (SNES_ACTIVE) return ready ? snes_save_size() : 0;
    return machine.cart_battery ? cart_ram_size + (has_rtc ? RTC_SAVE_BYTES : 0) : 0;
}
bool gb_emulator_save_dirty(void) { return ready && (SNES_ACTIVE ? snes_save_dirty() : NES_ACTIVE ? nes_save_dirty() : GG_ACTIVE ? gg_save_dirty() : machine.direct.sram_updated); }
bool gb_emulator_save_copy(uint8_t *dst, size_t size)
{
    if (GG_ACTIVE) return ready && gg_save_copy(dst, size);
    if (NES_ACTIVE) return ready && nes_save_copy(dst, size);
    if (SNES_ACTIVE) return ready && snes_save_copy(dst, size);
    if (!ready || !dst || !size || size != gb_emulator_save_size()) return false;
    if (cart_ram_size) memcpy(dst, cart_ram, cart_ram_size);
    if (has_rtc) {   /* "RTC2", 5 clock registers, pad, wall-clock seconds at 12 (0 = unknown) */
        rtc_sync();
        uint8_t *r = dst + cart_ram_size;
        const uint32_t wall = rtc_wall_last ? rtc_wall_last : 0;
        memset(r, 0, RTC_SAVE_BYTES); memcpy(r, "RTC2", 4); memcpy(r + 4, machine.cart_rtc, 5);
        r[12] = (uint8_t)wall; r[13] = (uint8_t)(wall >> 8); r[14] = (uint8_t)(wall >> 16); r[15] = (uint8_t)(wall >> 24);
    }
    return true;
}
bool gb_emulator_save_load(const uint8_t *src, size_t size)
{
    if (GG_ACTIVE) return ready && gg_save_load(src, size);
    if (NES_ACTIVE) return ready && nes_save_load(src, size);
    if (SNES_ACTIVE) return ready && snes_save_load(src, size);
    if (!ready || !src || !size || size != gb_emulator_save_size()) return false;
    if (cart_ram_size) memcpy(cart_ram, src, cart_ram_size);
    if (has_rtc && (!memcmp(src + cart_ram_size, "RTC1", 4) || !memcmp(src + cart_ram_size, "RTC2", 4))) {
        const uint8_t *r = src + cart_ram_size;
        memcpy(machine.cart_rtc, r + 4, 5);
        /* Time passed while the Sticky was off or on another game: move the clock on. */
        const uint32_t saved = r[0] == 'R' && r[3] == '2'
            ? (uint32_t)r[12] | (uint32_t)r[13] << 8 | (uint32_t)r[14] << 16 | (uint32_t)r[15] << 24 : 0;
        const uint32_t now = wall_now();
        rtc_wall_last = now;
        if (saved && now > saved) gb_catch_up_rtc_direct(&machine, now - saved);
        memcpy(machine.latched_rtc, machine.cart_rtc, 5);
        ESP_LOGI("gb", "PLAYER_RTC_LOAD,saved,%u,now,%u,advanced,%u", (unsigned)saved, (unsigned)now,
                 (unsigned)(saved && now > saved ? now - saved : 0));
    }
    machine.direct.sram_dirty = 0; machine.direct.sram_updated = 0; return true;
}
void gb_emulator_save_clean(void) { if (GG_ACTIVE) { gg_save_clean(); return; } if (NES_ACTIVE) { nes_save_clean(); return; } if (SNES_ACTIVE) { snes_save_clean(); return; } machine.direct.sram_dirty = 0; machine.direct.sram_updated = 0; }

size_t gb_emulator_audio_samples(int16_t *dst, size_t capacity)
{
    if (GG_ACTIVE || NES_ACTIVE || SNES_ACTIVE) return 0;   /* Game Gear / NES / SNES: no sound on the Sticky */
    if (!ready || !pending_audio_ready || !dst || capacity < pending_audio_count) return 0;
    memcpy(dst, pending_audio, pending_audio_count * sizeof(int16_t));
    pending_audio_ready = false;
    return pending_audio_count;
}

typedef struct {
    uint8_t magic[8];
    uint32_t version;
    uint32_t core_size;
    uint32_t apu_size;
    uint32_t lcd_size;
    uint32_t sample_phase;
} frontend_state_header;
static const uint8_t state_magic[8] = {'G','B','E','S','T','A','T','E'};

enum { CGB_PAL_STATE_BYTES = 64 + 64 + 2 };
static void cgb_pal_save(uint8_t *p)
{
    memcpy(p, pgb_cgb_bg_pal, 64); memcpy(p + 64, pgb_cgb_obj_pal, 64);
    p[128] = pgb_cgb_bcps; p[129] = pgb_cgb_ocps;
}
static void cgb_pal_load(const uint8_t *p)
{
    memcpy(pgb_cgb_bg_pal, p, 64); memcpy(pgb_cgb_obj_pal, p + 64, 64);
    pgb_cgb_bcps = p[128]; pgb_cgb_ocps = p[129];
    for (unsigned i = 0; i < 32; ++i) {
        pgb_cgb_bg_shade[i >> 2][i & 3] = pgb_cgb_shade_of(pgb_cgb_bg_pal, i);
        pgb_cgb_obj_shade[i >> 2][i & 3] = pgb_cgb_shade_of(pgb_cgb_obj_pal, i);
    }
}

void gb_emulator_set_cgb_lift(int lift)
{
    gg_set_lift(lift);
    nes_set_lift(lift);
    snes_set_lift(lift);
    if (lift < 0 || lift > 16) return;
    pgb_cgb_lift = lift;
    for (unsigned i = 0; i < 32; ++i) {
        pgb_cgb_bg_shade[i >> 2][i & 3] = pgb_cgb_shade_of(pgb_cgb_bg_pal, i);
        pgb_cgb_obj_shade[i >> 2][i & 3] = pgb_cgb_shade_of(pgb_cgb_obj_pal, i);
    }
}

size_t gb_emulator_state_size(void)
{
    if (GG_ACTIVE) return ready ? gg_state_size() : 0;
    if (NES_ACTIVE) return ready ? nes_state_size() : 0;
    if (SNES_ACTIVE) return ready ? snes_state_size() : 0;
    /* Game Boy Color games also keep their colour palette RAM (130 bytes) at the end. */
    return ready ? sizeof(frontend_state_header) + gb_get_state_size(&machine) + sizeof(apu) + GB_PACKED_BYTES +
                   (machine.is_cgb_mode ? CGB_PAL_STATE_BYTES : 0) : 0;
}
size_t gb_emulator_state_save(uint8_t *dst, size_t capacity)
{
    if (SNES_ACTIVE) return ready ? snes_state_pack(dst, capacity) : 0;
    const size_t size = gb_emulator_state_size();
    return size && capacity >= size && gb_emulator_state_copy(dst, size) ? size : 0;
}
bool gb_emulator_state_copy(uint8_t *dst, size_t size)
{
    if (GG_ACTIVE) return ready && gg_state_copy(dst, size);
    if (NES_ACTIVE) return ready && nes_state_copy(dst, size);
    if (SNES_ACTIVE) return ready && snes_state_copy(dst, size);
    if (!ready || !dst || size != gb_emulator_state_size()) return false;
    frontend_state_header header = {{'G','B','E','S','T','A','T','E'}, 2,
                                    gb_get_state_size(&machine), sizeof(apu), GB_PACKED_BYTES, sample_phase};
    memcpy(dst, &header, sizeof(header));
    gb_state_save(&machine, (char *)(dst + sizeof(header)));
    memcpy(dst + sizeof(header) + header.core_size, &apu, sizeof(apu));
    memcpy(dst + sizeof(header) + header.core_size + sizeof(apu), lcd, GB_PACKED_BYTES);
    if (machine.is_cgb_mode) cgb_pal_save(dst + sizeof(header) + header.core_size + sizeof(apu) + GB_PACKED_BYTES);
    return true;
}
bool gb_emulator_state_load(const uint8_t *src, size_t size)
{
    if (GG_ACTIVE) return ready && gg_state_load(src, size);
    if (NES_ACTIVE) return ready && nes_state_load(src, size);
    if (SNES_ACTIVE) return ready && snes_state_load(src, size);
    if (!ready || !src || size != gb_emulator_state_size()) return false;
    frontend_state_header header;
    memcpy(&header, src, sizeof(header));
    if (memcmp(header.magic, state_magic, sizeof(state_magic)) || header.version != 2 ||
        header.core_size != gb_get_state_size(&machine) || header.apu_size != sizeof(apu) || header.lcd_size != GB_PACKED_BYTES ||
        header.sample_phase >= GB_CLOCK_HZ) return false;
    char *aligned_core = large_alloc(header.core_size, false);
    if (!aligned_core) return false;
    memcpy(aligned_core, src + sizeof(header), header.core_size);
    const char *error = gb_state_load(&machine, aligned_core, header.core_size);
    free(aligned_core);
    if (error) return false;
    memcpy(&apu, src + sizeof(header) + header.core_size, sizeof(apu));
    memcpy(lcd, src + sizeof(header) + header.core_size + sizeof(apu), GB_PACKED_BYTES);
    if (machine.is_cgb_mode) cgb_pal_load(src + sizeof(header) + header.core_size + sizeof(apu) + GB_PACKED_BYTES);
    machine.audio.audio_mem = apu.audio_mem;
    if (machine.cart_battery && cart_ram_size) {
        machine.direct.sram_dirty = 1;
        machine.direct.sram_updated = 1;
    }
    pending_audio_ready = false;
    pending_audio_count = 0;
    sample_phase = header.sample_phase;
    return true;
}

/* Sticky: one-line CPU/IO snapshot for debugging stuck games ("rc cpu"). */
void gb_emulator_debug(char *out, size_t size)
{
    if (GG_ACTIVE) { snprintf(out, size, "GG_CPU,pc,%04x", gg_pc()); return; }
    if (NES_ACTIVE) { snprintf(out, size, "NES_CPU"); return; }
    if (SNES_ACTIVE) { snprintf(out, size, "SNES_CPU,pc,%06x", (unsigned)snes_pc()); return; }
    gb_s *gb = &machine;
    const uint16_t pc = gb->cpu_reg.pc;
    uint8_t code[6];
    for (unsigned i = 0; i < sizeof code; ++i) code[i] = __gb_read_full(gb, (uint16_t)(pc + i));
    snprintf(out, size,
             "GB_CPU,pc,%04x,sp,%04x,a,%02x,bc,%04x,de,%04x,hl,%04x,ime,%u,halt,%u,"
             "IE,%02x,IF,%02x,LCDC,%02x,STAT,%02x,LY,%02x,LYC,%02x,TAC,%02x,SC,%02x,bank,%u,"
             "code,%02x %02x %02x %02x %02x %02x",
             pc, gb->cpu_reg.sp, gb->cpu_reg.a, gb->cpu_reg.bc, gb->cpu_reg.de, gb->cpu_reg.hl,
             (unsigned)gb->gb_ime, (unsigned)gb->gb_halt, gb->gb_reg.IE, gb->gb_reg.IF,
             gb->gb_reg.LCDC, gb->gb_reg.STAT, gb->gb_reg.LY, gb->gb_reg.LYC, gb->gb_reg.TAC,
             gb->gb_reg.SC, (unsigned)gb->selected_rom_bank,
             code[0], code[1], code[2], code[3], code[4], code[5]);
}
