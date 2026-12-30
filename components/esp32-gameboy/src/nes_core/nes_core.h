#pragma once
/* NES core for Sticky Boy: agnes (MIT) with a scanline PPU that skips drawing
 * frames the e-ink screen will never show. The display reads the 256x240 NES
 * colour indices directly (nes_display_indices) and draws them at 1.5x; a small
 * 160x144 copy goes into the shared packed frame for screenshots/sleep screen. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool nes_validate_rom(const uint8_t *rom, size_t size);
size_t nes_rom_save_size(const uint8_t *rom, size_t size);
bool nes_init(const uint8_t *rom, size_t size, uint8_t *packed_frame);
void nes_shutdown(void);
void nes_frame(bool skip_render);
void nes_request_picture(void);   /* screen: draw the next frame */
void nes_buttons(uint8_t pressed);
void nes_set_lift(int lift);
/* Display side: pointer to the newest complete picture (swapped atomically),
 * shade per NES colour (0 white .. 3 black), and a counter bumped per picture. */
const uint8_t *const volatile *nes_display_indices(void);
const uint8_t *nes_shades(void);
const uint8_t *nes_lightness(void);   /* 64 entries, 0 (black) .. 31 (white) */
const volatile uint32_t *nes_picture_counter(void);

size_t nes_save_size(void);
bool nes_save_dirty(void);
void nes_save_clean(void);
bool nes_save_copy(uint8_t *dst, size_t size);
bool nes_save_load(const uint8_t *src, size_t size);
size_t nes_state_size(void);
bool nes_state_copy(uint8_t *dst, size_t size);
bool nes_state_load(const uint8_t *src, size_t size);
uint16_t nes_pc(void);
const uint8_t *nes_rom_header(void);   /* 16-byte iNES header of the loaded game, or NULL */
