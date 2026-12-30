#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "ssd1681_fast.h"
#include "controller.h"

void screen_draw_fps(uint8_t *frame, unsigned tenths);

void screen_draw_message(uint8_t *frame, const char *title,
                                  const char *line1, const char *line2, const char *footer);

void screen_draw_menu(uint8_t *frame, const char *title, const char *subtitle,
                              const char *const *items, unsigned count, unsigned selected);
void screen_draw_hud(uint8_t *frame);

void screen_draw_gray_motion_labels(uint8_t *frame, unsigned state, bool paused);

void screen_draw_value_menu(uint8_t *frame, const char *value, const char *const *items, unsigned selected);

void screen_draw_controller_status(uint8_t *frame, controller_status_t status);
void screen_draw_qr_page(uint8_t *frame, const char *title, const char *payload,
                         const char *line1, const char *line2, const char *footer);
int screen_menu_row_at(const char *const *items, unsigned count, unsigned selected, int cx, int cy);
int screen_value_menu_row_at(int cx, int cy);

void screen_draw_progress(uint8_t *frame, const char *title, const char *line1, const char *line2, unsigned percent);
void screen_draw_battery(uint8_t *frame, int percent, bool usb, const char *big, const char *line1, const char *line2);
void screen_draw_storage(uint8_t *frame, const char *label1, const char *text1, unsigned used1,
                         const char *label2, const char *text2, int used2);
/* Rows per page of the last drawn menu (5 with a header line, else 6). */
unsigned screen_menu_rows(void);
void screen_draw_sleep(uint8_t *frame, bool picture, const char *line1, const char *line2, const char *line3);
int screen_menu_arrow_at(int cx, int cy);
const uint8_t *screen_draw_text_layer(void);
void screen_draw_viewer(uint8_t *frame, const char *caption, bool prev, bool next);
