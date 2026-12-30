#pragma once

#include <stdint.h>
#include "esp_err.h"

esp_err_t sticky_touch_start(void);
uint8_t sticky_touch_buttons(void);
uint32_t sticky_touch_reports(void);
/* Counts each new finger-down anywhere on the screen, in menus too. */
uint32_t sticky_touch_taps(void);
/* Remote-control test hooks (remote.c). */
void sticky_touch_inject(uint8_t mask, unsigned ms);
void sticky_touch_inject_tap(void);
/* Menus: true once per new tap; *seq tracks the last tap seen. Portrait 480x800 coords. */
#include <stdbool.h>
bool sticky_touch_tap_position(uint32_t *seq, int *x, int *y);
/* Super Nintendo layout: X/Y/A/B diamond and L/R pills (must match pad_bitmap_snes.h).
 * Extra buttons come back as STICKY_SNES_* bits. */
enum { STICKY_SNES_X = 1, STICKY_SNES_Y = 2, STICKY_SNES_L = 4, STICKY_SNES_R = 8 };
void sticky_touch_set_snes(bool snes);
uint8_t sticky_touch_snes_extra(void);
