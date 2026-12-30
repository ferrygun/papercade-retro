#include "menu.h"
#include "display_config.h"
#include "gb_emulator.h"
#include "input.h"
#include "screen.h"
#include "screen_draw.h"
#include "sticky_touch.h"
#include "sound.h"
#include "battery.h"
#include "settings_ui.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "player";

/* Auto-sleep: when set, a menu with no input for this long returns MENU_IDLE. */
static int64_t idle_timeout_us;
void menu_set_idle_timeout(int64_t us) { idle_timeout_us = us; }

static int choose(const char *title, const char *subtitle, const char *const *items,
                  unsigned count, unsigned *selected, int *direction, const char *value)
{
    const char *visible[count + 1]; unsigned indices[count + 1], visible_count = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (items[i][0] == '\033') continue;
        indices[visible_count] = i; visible[visible_count++] = items[i];
    }
    if (!visible_count) return -1;
    /* Sticky: every menu except Home gets a visible BACK row, so nobody has to
     * know about the hidden "hold OK" gesture. */
    const unsigned BACK_ROW = ~0u;
    if (!value && strcmp(title, "HOME")) { indices[visible_count] = BACK_ROW; visible[visible_count++] = "BACK"; }
    unsigned cursor = 0;
    for (unsigned i = 0; i < visible_count; ++i) if (indices[i] == *selected) cursor = i;
    bool redraw = true;
    bool badge = !value && (!strcmp(title,"HOME") || !strcmp(title,"CONTROLLER"));
    controller_status_t status = controller_status();
    int64_t status_check = 0;
    uint8_t held = input_buttons();
    uint32_t tap_seq = 0; int tx, ty;
    (void)sticky_touch_tap_position(&tap_seq, &tx, &ty);   /* ignore taps from before this menu */
    int64_t last_activity = esp_timer_get_time();
    while (!screen_failed()) {
        if (settings_extra(EXTRA_LOW_BATTERY_OFF) && battery_critical()) {
            ESP_LOGW(TAG, "PLAYER_LOW_BATTERY_OFF,%s", title);
            return MENU_IDLE;   /* callers save and power off */
        }
        if (idle_timeout_us && esp_timer_get_time() - last_activity > idle_timeout_us) {
            ESP_LOGI(TAG, "PLAYER_MENU_IDLE,%s", title);
            return MENU_IDLE;
        }
        if (indices[cursor] != BACK_ROW) *selected = indices[cursor];
        if (badge && esp_timer_get_time() >= status_check) {
            controller_status_t next = controller_status();
            if (next != status) { status=next;redraw=true; }
            status_check = esp_timer_get_time()+200000;
        }
        if (redraw) {
            if (value) screen_draw_value_menu(screen_panel(), value, visible, cursor);
            else screen_draw_menu(screen_panel(), title, subtitle, visible, visible_count, cursor);
            if (badge) screen_draw_controller_status(screen_panel(),status);
            if (!screen_present(true)) return -2;
            redraw = false;
            ESP_LOGI(TAG, "PLAYER_MENU,%s,selected,%u,item,%s", title, *selected, visible[cursor]);
        }
        /* Sticky: tap a row to choose it. Menus are drawn at 2x in the portrait
         * box x 40..439, y 80..479. */
        if (sticky_touch_tap_position(&tap_seq, &tx, &ty)) {
            last_activity = esp_timer_get_time();
            const int cx = (tx - 40) / 2, cy = (ty - 80) / 2;
            const int arrow = value || tx < 40 || ty < 80 ? 0 : screen_menu_arrow_at(cx, cy);
            if (arrow) {   /* page arrows: jump to the first item of the other page */
                const unsigned rows = screen_menu_rows(), page = cursor / rows;
                const unsigned pages = (visible_count + rows - 1) / rows;
                if (arrow < 0 && page > 0) cursor = (page - 1) * rows;
                else if (arrow > 0 && page + 1 < pages) cursor = (page + 1) * rows;
                ESP_LOGI(TAG, "PLAYER_MENU_PAGE,%s,%d", title, arrow);
                sound_play(SOUND_MOVE);
                redraw = true; continue;
            }
            int row = tx < 40 || ty < 80 ? -1 :
                      value ? screen_value_menu_row_at(cx, cy)
                            : screen_menu_row_at(visible, visible_count, cursor, cx, cy);
            if (row >= 0) {
                const unsigned target = value ? (unsigned)row : (cursor / screen_menu_rows()) * screen_menu_rows() + (unsigned)row;
                if (target < visible_count) {
                    cursor = target;
                    if (indices[cursor] == BACK_ROW) return -1;
                    *selected = indices[cursor];
                    if (direction) *direction = 1;
                    ESP_LOGI(TAG, "PLAYER_MENU_TAP,%s,item,%s", title, visible[cursor]);
                    return (int)*selected;
                }
            }
        }
        unsigned hardware = input_hardware_event();
        if (hardware == INPUT_PC) { status=controller_status();redraw=true;continue; }
        uint8_t raw = input_buttons(), pressed = raw & (uint8_t)~held;
        held = raw;
        if (hardware || raw) last_activity = esp_timer_get_time();
        if (hardware == INPUT_BACK || (pressed & GB_BTN_B)) return -1;
        if ((hardware == INPUT_SELECT || (pressed & (GB_BTN_A | GB_BTN_START))) && indices[cursor] == BACK_ROW) return -1;
        if (hardware == INPUT_SELECT || (pressed & (GB_BTN_A | GB_BTN_START | (direction ? GB_BTN_LEFT | GB_BTN_RIGHT : 0)))) {
            if (hardware == INPUT_SELECT && direction && strchr(items[*selected], ':')) {
                const char *adjust[] = {"INCREASE", "DECREASE"}; unsigned action = 0;
                int result = choose("ADJUST", "", adjust, 2, &action, NULL, items[*selected]);
                if (result == -2) return -2;
                if (result >= 0) { *direction = result == 0 ? 1 : -1; return (int)*selected; }
                redraw = true; continue;
            }
            if (direction) *direction = pressed & GB_BTN_LEFT ? -1 : 1;
            return (int)*selected;
        }
        if (hardware == INPUT_NEXT || hardware == INPUT_PREVIOUS || (pressed & (GB_BTN_UP | GB_BTN_DOWN))) {
            if (hardware == INPUT_PREVIOUS || (pressed & GB_BTN_UP)) cursor = (cursor + visible_count - 1) % visible_count;
            else cursor = (cursor + 1) % visible_count;
            sound_play(SOUND_MOVE);
            redraw = true; continue;
        }
        int busy = screen_service();
        if (busy < 0) return -2;
        if (!busy) vTaskDelay(pdMS_TO_TICKS(10));
    }
    screen_close(); return -2;
}

int menu_choose(const char *title, const char *subtitle, const char *const *items,
                unsigned count, unsigned *selected, int *direction)
{
    const int r = choose(title, subtitle, items, count, selected, direction, NULL);
    if (r >= 0) sound_play(SOUND_SELECT); else if (r == -1) sound_play(SOUND_BACK);
    return r;
}

void menu_notice(const char *title, const char *line1, const char *line2)
{
    if (!screen_message(title, line1, line2, "")) return;
    input_wait_release(); input_clear_events();
    uint32_t tap_seq = 0; int tx, ty;
    (void)sticky_touch_tap_position(&tap_seq, &tx, &ty);
    while (!input_hardware_event() && !(input_buttons() & (GB_BTN_A | GB_BTN_B)) &&
           !sticky_touch_tap_position(&tap_seq, &tx, &ty)) vTaskDelay(pdMS_TO_TICKS(20));
    input_wait_release();
}

bool menu_confirm_labels(const char *title, const char *question, const char *keep, const char *action)
{
    const char *items[] = {keep, action}; unsigned selected = 0;
    return choose(title, "", items, 2, &selected, NULL, question) == 1;
}

bool menu_confirm(const char *title, const char *question, const char *action)
{
    const char *items[] = {"KEEP CURRENT", action}; unsigned selected = 0;
    return choose(title, "", items, 2, &selected, NULL, question) == 1;
}
