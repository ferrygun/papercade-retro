#pragma once
/* SNES core for Sticky Boy: Snes9x 2005 as ported to ESP32 by Retro-Go
 * (licence: vendor/LICENSE, non-commercial). The picture goes to the display the
 * same way as the NES one: a 256x240 buffer of shade indices (the 224 SNES lines
 * sit in rows 8..231, which the NES path shows), plus a 160x144 2-bit copy in the
 * shared packed frame for screenshots and the sleep screen. No sound is made. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SNES_ROM_SPARE (0x10000u + 0x200u)   /* extra bytes the ROM buffer must have after the file */
#define SNES_MAX_ROM_BYTES (4u * 1024u * 1024u + 512u)

bool snes_validate_rom(const uint8_t *rom, size_t size);
size_t snes_rom_save_size(const uint8_t *rom, size_t size);
const char *snes_rom_problem(const uint8_t *rom, size_t size);   /* NULL if it should run */
/* rom must stay alive until snes_shutdown and have SNES_ROM_SPARE writable bytes after size. */
bool snes_init(uint8_t *rom, size_t size, uint8_t *packed_frame);
void snes_shutdown(void);
void snes_frame(bool skip_render);
void snes_request_picture(void);   /* screen: draw the next frame */
void snes_buttons(uint8_t pressed);
/* The other SNES buttons, read every frame: bits X = 1, Y = 2, L = 4, R = 8. */
enum { SNES_EXTRA_X = 1, SNES_EXTRA_Y = 2, SNES_EXTRA_L = 4, SNES_EXTRA_R = 8 };
void snes_set_extra_source(uint8_t (*source)(void));
void snes_set_lift(int lift);   /* ignored: SNES has its own contrast */
void snes_set_auto_contrast(bool on);
void snes_set_brightness(int level);   /* SETTINGS > SNES PICTURE > BRIGHTNESS, 0..16 */   /* SETTINGS > SNES CONTRAST: AUTO (default) / NORMAL */
const uint8_t *const volatile *snes_display_indices(void);
const uint8_t *snes_shades(void);
const uint8_t *snes_lightness(void);   /* 64 entries, 0 (black) .. 31 (white) */
const volatile uint32_t *snes_picture_counter(void);

size_t snes_save_size(void);
bool snes_save_dirty(void);
void snes_save_clean(void);
bool snes_save_copy(uint8_t *dst, size_t size);
bool snes_save_load(const uint8_t *src, size_t size);
size_t snes_state_size(void);   /* buffer size for a checkpoint (packed ones are smaller) */
size_t snes_state_pack(uint8_t *dst, size_t capacity);   /* bytes used, 0 on failure */
bool snes_state_copy(uint8_t *dst, size_t size);
bool snes_state_load(const uint8_t *src, size_t size);
uint32_t snes_pc(void);
void snes_debug_set(const char *knob, int value);   /* testing only */
