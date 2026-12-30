#pragma once
/* Sega Game Gear core for Sticky Boy: Z80 (superzazu/z80, MIT) + a small
 * Mode 4 VDP written for this project. Output is the same 160x144 2-bit
 * packed frame the Game Boy core produces, so the rest of the player
 * (display, screenshots, sleep screen) works unchanged. No sound. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool gg_validate_rom(const uint8_t *rom, size_t size);
bool gg_init(const uint8_t *rom, size_t size, uint8_t *packed_frame);
void gg_shutdown(void);
void gg_frame(bool skip_render);
/* Game Boy button bits (A=1 B=2 SELECT=4 START=8 RIGHT=16 LEFT=32 UP=64 DOWN=128). */
void gg_buttons(uint8_t pressed);
void gg_set_lift(int lift);

size_t gg_save_size(void);          /* battery RAM (32 KB) */
bool gg_save_dirty(void);
void gg_save_clean(void);
bool gg_save_copy(uint8_t *dst, size_t size);
bool gg_save_load(const uint8_t *src, size_t size);

size_t gg_state_size(void);
bool gg_state_copy(uint8_t *dst, size_t size);
bool gg_state_load(const uint8_t *src, size_t size);
uint16_t gg_pc(void);
