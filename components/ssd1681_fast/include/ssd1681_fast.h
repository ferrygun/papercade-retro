#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define SSD1681_WIDTH 200
#define SSD1681_HEIGHT 200
#define SSD1681_FRAME_BYTES 5000
#define SSD1681_SPI_HZ 10000000
#define SSD1681_LUT_BYTES 153
#define SSD1681_MAX_UPDATES 1000002
#define CLEAN_REFRESH_INTERVAL 2400

typedef struct ssd1681_device *ssd1681_handle_t;
/* Select only after full cleaning, before partial preparation. Full cleaning
 * restores 10 MHz. SSD1681 Rev 0.13, p5/p37: maximum SPI write clock 20 MHz. */
esp_err_t ssd1681_vendor_set_fast_transport(ssd1681_handle_t dev, bool enabled);
typedef struct {
    int64_t busy_us;       /* ISR timestamps: rising to falling BUSY edge. */
    int64_t activation_us; /* Master activation through task completion. */
} ssd1681_timing_t;

/* Single task owns this synchronous driver. No public raw-command interface. */
esp_err_t ssd1681_create(ssd1681_handle_t *out);
/* Set before power-on for sustained gameplay; otherwise the driver enforces SSD1681_MAX_UPDATES. */
esp_err_t ssd1681_enable_continuous_play(ssd1681_handle_t dev);
esp_err_t ssd1681_power_on(ssd1681_handle_t dev);
esp_err_t ssd1681_write_frame(ssd1681_handle_t dev, const uint8_t *frame,
                            size_t length, bool previous, int64_t *upload_us);
esp_err_t ssd1681_analog_power(ssd1681_handle_t dev, bool on,
                             ssd1681_timing_t *timing);
esp_err_t ssd1681_power_off(ssd1681_handle_t dev);
esp_err_t ssd1681_destroy(ssd1681_handle_t dev);

/* Fixed Waveshare V2 packages with their volatile voltage/end settings. No call accepts a
 * caller-supplied LUT. Partial scans need a completed full; errors latch a fault and cut panel power. */
esp_err_t ssd1681_vendor_full(ssd1681_handle_t dev, const uint8_t *frame,
                            size_t length, ssd1681_timing_t *timing);
#define SSD1681_MIXED_MAX_DRIVEN_PIXELS (SSD1681_WIDTH * SSD1681_HEIGHT)
/* Fixed BB/WW-VSS waveform, power retained between scans; select after full, before partial entry.
 * Both planes are written before every activation: (R,BW) 00 HOLD, 10 BLACK, 01 WHITE, masks disjoint. */
esp_err_t ssd1681_vendor_enable_mixed(ssd1681_handle_t dev);
esp_err_t ssd1681_vendor_mixed_scan(ssd1681_handle_t dev, const uint8_t *black_mask,
                                  const uint8_t *white_mask, size_t length,
                                  ssd1681_timing_t *timing);
/* Fixed 4/2/1-frame timing; select after mixed mode, before partial setup. 2 and 1 shorten only G0;
 * 1 also zeroes G1 B, keeping G1 A. Full/power-off restore the 17-frame timing. */
esp_err_t ssd1681_vendor_set_mixed_frames(ssd1681_handle_t dev, unsigned frames);
/* Resume a prepared mixed session after analog-off, preserving LUT and RAM: power startup only,
 * no pixel activation, counter increment or hardware reset. */
esp_err_t ssd1681_vendor_mixed_resume(ssd1681_handle_t dev, ssd1681_timing_t *timing);

/* FR[1] code 0..7 for one-frame explicit masks, analog off only. Full refresh resets to 2. */
esp_err_t ssd1681_vendor_gray_frame_rate(ssd1681_handle_t d, unsigned code);
#include "ssd1681_gray_waveform.h"
/* VSL presets: 0 stock -15V, 1 -13V, 2 -11V, 3 -9V. Needs FR7 explicit one-frame masks and analog off;
 * full refresh or power reset restores stock. There is no raw voltage or OTP API. */
esp_err_t ssd1681_vendor_gray_strength(ssd1681_handle_t d, unsigned preset);
/* Needs analog off and the FR7 explicit base; full refresh resets NORMAL. Special masks are only
 * allowed in a weak mode that assigns code 11, and the three masks must be pairwise disjoint. */
esp_err_t ssd1681_vendor_gray_wave_mode(ssd1681_handle_t d, unsigned mode);
esp_err_t ssd1681_vendor_gray_wave_scan(ssd1681_handle_t d,
    const uint8_t *black, const uint8_t *white, const uint8_t *special,
    size_t length, ssd1681_timing_t *timing);

/* Sticky: true while a game is on screen (3x game-only layout). */
void ssd1681_set_game_view(bool on);

/* Sticky: screen speed experiment, built-in waveforms only (see ssd1677_sticky.c). */
void seeed_epaper_ssd1677_set_fast(int level, int temp);
void seeed_epaper_ssd1677_menu_wave(bool quick);
/* Play: start quick refreshes and return at once; later panel commands wait for them. */
void seeed_epaper_ssd1677_async_refresh(bool on);   /* menus: quick custom vs built-in waveform */
/* Menus: after quick updates, redraw what changed with the panel's clean waveform. */
bool ssd1681_menu_needs_clean(ssd1681_handle_t d);
esp_err_t ssd1681_menu_clean(ssd1681_handle_t d);
void ssd1681_set_quick_menus(bool on);
/* Level 4 custom waveform knobs (see ssd1677_sticky.c); negative = keep. */
void seeed_epaper_ssd1677_set_custom(int frames, int touch, int fr, int clean);
/* Sticky: packed 2-bit game image for 3x3 halftone shading (NULL = off), and a toggle. */
void ssd1681_set_game_shades(const uint8_t *packed);
void ssd1681_set_halftone(bool on);
void ssd1681_set_window_upload(bool on);
/* Trail fix: 0 off, 1-2 extra pushes for pixels that just turned white (black too if black_too). */
void ssd1681_set_trail_fix(unsigned extra, bool black_too);
/* Status line: battery percent (-1 unknown), USB power, charging; game name shown in play. */
void ssd1681_set_battery(int percent, bool usb, bool charging);
/* Shown next to the percentage: minutes left (or until full when to_full); -1 hides it. */
void ssd1681_set_battery_time(int minutes, bool to_full);
void ssd1681_set_status_title(const char *name);
/* Short back-and-forth shake before each push: pairs 0..4 (0 off), frames 1..4, away 0/1; -1 keeps. */
void seeed_epaper_ssd1677_set_wiggle(int pairs, int frames, int away);
/* Grey tuning: black dots per 16 for light/dark grey; cluster 1 = clumped dots (-1 keep). */
void ssd1681_set_tone(unsigned light, unsigned dark, int cluster);
/* Papercade picture options (all live, defaults = the look before 27 Oct 2026):
 * NES/SNES brightness per colour (0 black .. 31 white, 64 entries; NULL = none). */
void ssd1681_set_nes_lightness(const uint8_t *light64);
/* NES/SNES grey levels: 4 (default) or 17. */
void ssd1681_set_levels(unsigned levels);
/* NES/SNES even stretching (area blend of neighbouring pixels), only with 17 levels. */
void ssd1681_set_smooth(bool on);
/* Sharpen when still: frames per phase of one deeper push when play goes idle (0 = off). */
void ssd1681_set_settle(unsigned frames);
/* Test card in the game area (grey steps, ramp, lines) while a game is open. */
void ssd1681_set_testcard(bool on);
/* Darkness of the 17-level greys: black dots per 16 at the old light/dark grey (Game Boy unaffected). */
void ssd1681_set_level_tone(unsigned light, unsigned dark);
bool seeed_epaper_ssd1677_deep_push(int frames);
void seeed_epaper_ssd1677_deep_push_done(void);

/* Full-resolution 1-bit picture drawn over the menu canvas (NULL clears). */
/* Touch controller drawing: false = Game Boy style, true = Super Nintendo (X/Y/A/B, L, R). */
void ssd1681_set_pad_style(bool snes);
/* Called as the panel starts refreshing each game picture (NES/SNES draw on request). */
void ssd1681_set_picture_request(void (*fn)(void));
void ssd1681_set_overlay(const uint8_t *bits, unsigned w, unsigned h, unsigned x, unsigned y);
/* Full-resolution menu text layer (400x400, 1 = flip), drawn over the menu canvas. */
void ssd1681_set_text_layer(const uint8_t *bits);
/* NES picture source (NULL = off). See ssd1677_compat.c. */
void ssd1681_set_nes_source(const uint8_t *const volatile *picture, const uint8_t *shade64,
                            const volatile uint32_t *counter);
