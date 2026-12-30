#include "settings_ui.h"
#include "snes_core.h"
#include "battery.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "screen_draw.h"
#include "display_config.h"
#include "menu.h"
#include <inttypes.h>
#include "sticky_touch.h"
#include "input.h"
#include "screen.h"
#include "gb_emulator.h"
#include "ssd1681_fast.h"
#include "game_storage.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "upload_mode.h"
#include "sound.h"
#include "esp_log.h"
#include <stdio.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"

static const char *TAG = "player";
static nvs_handle_t settings;
static const char *const extra_keys[EXTRA_COUNT] = {"x_wake", "x_sleep", "x_lowbat", "x_temp", "x_cover", "x_sound"};
static const char *const extra_names[EXTRA_COUNT] = {"WAKE INTO GAME", "SLEEP SCREEN", "LOW BATTERY OFF",
                                                     "TEMP TUNING", "GAME COVERS", "SOUNDS"};
static bool extras[EXTRA_COUNT] = {true, true, true, true, true, true};
static uint8_t sound_level = 2;   /* SOUNDS: 0 off, 1 low, 2 medium, 3 high */
static const char *const level_names[4] = {"OFF", "LOW", "MEDIUM", "HIGH"};
bool settings_extra(extra_t e)
{
    if (e == EXTRA_SOUNDS) return sound_level > 0;
    return e < EXTRA_COUNT && extras[e];
}
static bool sound_enabled = true;
static uint8_t cgb_lift = 12;   /* Game Boy Color brightness, 0..16 */
static uint8_t snes_contrast = 1;   /* 1 = AUTO, 0 = NORMAL */
static uint8_t snes_light = 0;      /* SNES brightness 0..16 */
static uint8_t nes_greys = 1;       /* NES/SNES: 1 = 17 SMOOTH greys, 0 = 4 CLASSIC */
static uint8_t nes_dark = 3;        /* NES/SNES 17-grey darkness step 1..4 */
static uint8_t nes_even = 0;        /* NES/SNES even stretch, off by default */
static const uint8_t dark_steps[4][2] = {{7, 13}, {10, 15}, {12, 15}, {14, 15}};   /* light, dark grey (dots per 16) */
static void apply_nes_picture(void)
{
    ssd1681_set_levels(nes_greys ? 17 : 4);
    ssd1681_set_level_tone(dark_steps[nes_dark - 1][0], dark_steps[nes_dark - 1][1]);
    ssd1681_set_smooth(nes_even != 0);
}
/* How grey is drawn: 0 original (whole pixels), 1 fine pattern, 2 clustered pattern. */
static uint8_t picture = 2;
/* TRAIL FIX: 0 off, 1 on (dots turning white get an extra push), 2 strong (two),
 * 3 both sides (dots turning black too: best on dark backgrounds, e.g. Tetris). */
static uint8_t trail = 3;
static const char *const trail_names[] = {"OFF", "ON", "STRONG", "BOTH SIDES"};
static void apply_trail(void) { ssd1681_set_trail_fix(trail == 3 ? 1 : trail, trail == 3); }
static const char *const picture_names[] = {"ORIGINAL", "FINE", "CLUSTER"};

static void apply_picture(void)
{
    ssd1681_set_halftone(picture != 0);
    if (picture == 1) ssd1681_set_tone(6, 12, 0);
    else ssd1681_set_tone(7, 13, 1);
}

void settings_ui_init(nvs_handle_t nvs) { settings = nvs; }
bool settings_ui_sound_enabled(void) { return sound_enabled; }

void settings_ui_load_display(void)
{
    display_config_t config = display_config_get();
    config.mode = DISPLAY_DITHERED;
    config.dither_black_pulses = 1;
    config.dither_white_pulses = 1;
    display_config_set(&config);
    ESP_LOGI(TAG, "PLAYER_DITHER_SETTINGS,black,%u,white,%u", config.dither_black_pulses, config.dither_white_pulses);
    ESP_LOGI(TAG, "PLAYER_SETTINGS,mode,%u", config.mode);
}

void settings_ui_load_toggles(void)
{
    display_config_t config = display_config_get();
    uint8_t stored_fps=0;
    if (nvs_get_u8(settings,"show_fps",&stored_fps)==ESP_OK && stored_fps<=1)
        config.show_fps=stored_fps;
    display_config_set(&config);
    ESP_LOGI(TAG,"PLAYER_FPS,enabled,%u",config.show_fps);
    uint8_t stored_picture = 2;
    if (nvs_get_u8(settings, "picture", &stored_picture) == ESP_OK && stored_picture <= 2) picture = stored_picture;
    apply_picture();
    ESP_LOGI(TAG, "PLAYER_PICTURE,%s", picture_names[picture]);
    uint8_t stored_trail = 3;
    if (nvs_get_u8(settings, "trailfix", &stored_trail) == ESP_OK && stored_trail <= 3) trail = stored_trail;
    apply_trail();
    ESP_LOGI(TAG, "PLAYER_TRAIL_FIX,%s", trail_names[trail]);
    uint8_t stored_lift = 12;
    if (nvs_get_u8(settings, "cgb_lift", &stored_lift) == ESP_OK && stored_lift <= 16) cgb_lift = stored_lift;
    gb_emulator_set_cgb_lift(cgb_lift);
    ESP_LOGI(TAG, "PLAYER_CGB_LIFT,%u", cgb_lift);
    uint8_t stored_ctr = 1;
    if (nvs_get_u8(settings, "snes_ctr", &stored_ctr) == ESP_OK && stored_ctr <= 1) snes_contrast = stored_ctr;
    snes_set_auto_contrast(snes_contrast);
    ESP_LOGI(TAG, "PLAYER_SNES_CONTRAST,%s", snes_contrast ? "AUTO" : "NORMAL");
    uint8_t stored_sl = 0;
    if (nvs_get_u8(settings, "snes_light", &stored_sl) == ESP_OK && stored_sl <= 16) snes_light = stored_sl;
    snes_set_brightness(snes_light);
    ESP_LOGI(TAG, "PLAYER_SNES_LIGHT,%u", snes_light);
    uint8_t v8 = 1;
    if (nvs_get_u8(settings, "nes_greys", &v8) == ESP_OK && v8 <= 1) nes_greys = v8;
    v8 = 3;
    if (nvs_get_u8(settings, "nes_dark", &v8) == ESP_OK && v8 >= 1 && v8 <= 4) nes_dark = v8;
    v8 = 0;
    if (nvs_get_u8(settings, "nes_even", &v8) == ESP_OK && v8 <= 1) nes_even = v8;
    apply_nes_picture();
    ESP_LOGI(TAG, "PLAYER_NES_PICTURE,greys,%u,dark,%u,even,%u", nes_greys ? 17 : 4, nes_dark, nes_even);
    uint8_t stored_sound = 1;
    if (nvs_get_u8(settings, "sound", &stored_sound) == ESP_OK && stored_sound <= 1)
        sound_enabled = stored_sound;
    for (unsigned e = 0; e < EXTRA_COUNT; ++e) {
        uint8_t v = 1;
        if (nvs_get_u8(settings, extra_keys[e], &v) == ESP_OK && v <= 1) extras[e] = v;
        ESP_LOGI(TAG, "PLAYER_EXTRA,%s,%d", extra_names[e], extras[e]);
    }
    uint8_t lv = 2;
    if (nvs_get_u8(settings, "x_vol", &lv) == ESP_OK && lv <= 3) sound_level = lv;
    sound_set_level(sound_level);
    ESP_LOGI(TAG, "PLAYER_SOUND_LEVEL,%s", level_names[sound_level]);
}


static esp_err_t save_value(const char *key, uint8_t next, uint8_t previous)
{
    esp_err_t error = nvs_set_u8(settings, key, next);
    if (error) return error;
    error = nvs_commit(settings);
    if (error) {
        /* Prevent a later successful commit from applying this failed edit. */
        (void)nvs_set_u8(settings, key, previous);
        (void)nvs_commit(settings);
    }
    return error;
}

static void extras_menu(void)
{
    unsigned selected = 0;
    while (!screen_failed()) {
        static char labels[EXTRA_COUNT][32];
        const char *items[EXTRA_COUNT];
        for (unsigned e = 0; e < EXTRA_COUNT; ++e) {
            snprintf(labels[e], sizeof labels[e], "%s: %s", extra_names[e],
                     e == EXTRA_SOUNDS ? level_names[sound_level] : extras[e] ? "ON" : "OFF");
            items[e] = labels[e];
        }
        int choice = menu_choose("EXTRAS", "", items, EXTRA_COUNT, &selected, NULL);
        if (choice < 0) return;
        if (choice == EXTRA_SOUNDS) {   /* OFF -> LOW -> MEDIUM -> HIGH -> OFF, with a sample beep */
            const uint8_t next = (uint8_t)((sound_level + 1) % 4);
            if (save_value("x_vol", next, sound_level) != ESP_OK) {
                menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
                continue;
            }
            sound_level = next;
            sound_set_level(next);
            sound_play(SOUND_SELECT);
            ESP_LOGI(TAG, "PLAYER_SOUND_LEVEL,%s", level_names[next]);
            continue;
        }
        const bool next = !extras[choice];
        if (save_value(extra_keys[choice], next, extras[choice]) != ESP_OK) {
            menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
            continue;
        }
        extras[choice] = next;
        if (choice == EXTRA_SOUNDS) sound_set_enabled(next);
        ESP_LOGI(TAG, "PLAYER_EXTRA,%s,%d", extra_names[choice], next);
    }
}

static void toggle_fps(void)
{
    unsigned selected = 0;
    while (!screen_failed()) {
        display_config_t config = display_config_get(); char label[32];
        bool value = config.show_fps;
        snprintf(label, sizeof label, "SHOW FPS: %s", value ? "ON" : "OFF");
        const char *items[] = {label};
        if (menu_choose("FPS", "", items, 1, &selected, NULL) < 0) return;
        esp_err_t error = save_value("show_fps", !value, value);
        if (error) menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
        else { config.show_fps = !value; display_config_set(&config); }
    }
}

/* Game Boy Color brightness: how much mid-tone colours are lifted before they are
 * turned into the screen's 4 shades. Normal Game Boy games are not affected. */
static void choose_cgb_lift(void)
{
    static const uint8_t levels[] = {0, 4, 8, 10, 12, 14, 16};
    static const char *labels[] = {"0 ORIGINAL", "4", "8", "10", "12 DEFAULT", "14", "16 BRIGHTEST"};
    unsigned selected = 4;
    for (unsigned i = 0; i < sizeof levels; ++i) if (levels[i] == cgb_lift) selected = i;
    int choice = menu_choose("GBC BRIGHTNESS", "GAME BOY COLOR GAMES ONLY", labels, sizeof levels, &selected, NULL);
    if (choice < 0) return;
    const uint8_t next = levels[choice];
    if (save_value("cgb_lift", next, cgb_lift) != ESP_OK) {
        menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
        return;
    }
    cgb_lift = next;
    gb_emulator_set_cgb_lift(cgb_lift);
}

/* Super Nintendo picture: CONTRAST (AUTO / NORMAL) and BRIGHTNESS (mid-tone lift). */
static void choose_snes_brightness(void)
{
    static const uint8_t levels[] = {0, 2, 4, 6, 8, 12, 16};
    static const char *labels[] = {"0 ORIGINAL", "2", "4", "6", "8", "12", "16 BRIGHTEST"};
    unsigned selected = 0;
    for (unsigned i = 0; i < sizeof levels; ++i) if (levels[i] == snes_light) selected = i;
    int choice = menu_choose("SNES BRIGHTNESS", "LIGHTER MID-GREYS", labels, sizeof levels, &selected, NULL);
    if (choice < 0) return;
    if (save_value("snes_light", levels[choice], snes_light) != ESP_OK) {
        menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
        return;
    }
    snes_light = levels[choice];
    snes_set_brightness(snes_light);
}

/* NES and SNES greys: 17 SMOOTH or 4 CLASSIC, darkness of the 17 greys, even stretch. */
static void choose_nes_option(const char *title, const char *key, uint8_t *value,
                              const char *const *labels, const uint8_t *values, unsigned n)
{
    unsigned selected = 0;
    for (unsigned i = 0; i < n; ++i) if (values[i] == *value) selected = i;
    int choice = menu_choose(title, "NES AND SNES GAMES", labels, n, &selected, NULL);
    if (choice < 0) return;
    if (save_value(key, values[choice], *value) != ESP_OK) {
        menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
        return;
    }
    *value = values[choice];
    apply_nes_picture();
}

static void choose_snes_contrast(void);
static void snes_picture_menu(void)
{
    static const char *grey_labels[] = {"17 SMOOTH (DEFAULT)", "4 CLASSIC"};
    static const uint8_t grey_values[] = {1, 0};
    static const char *dark_labels[] = {"1 LIGHTEST", "2", "3 (DEFAULT)", "4 DARKEST"};
    static const uint8_t dark_values[] = {1, 2, 3, 4};
    static const char *even_labels[] = {"OFF (DEFAULT)", "ON"};
    static const uint8_t even_values[] = {0, 1};
    unsigned selected = 0;
    while (!screen_failed()) {
        char c[32], b[32], g[32], k[32], e[32];
        snprintf(c, sizeof c, "CONTRAST: %s", snes_contrast ? "AUTO" : "NORMAL");
        snprintf(b, sizeof b, "BRIGHTNESS: %u", snes_light);
        snprintf(g, sizeof g, "GREYS: %s", nes_greys ? "17 SMOOTH" : "4 CLASSIC");
        snprintf(k, sizeof k, "DARKNESS: %u", nes_dark);
        snprintf(e, sizeof e, "EVEN STRETCH: %s", nes_even ? "ON" : "OFF");
        const char *items[] = {c, b, g, k, e};
        int choice = menu_choose("NES AND SNES PICTURE", "FIRST TWO: SNES ONLY", items, 5, &selected, NULL);
        if (choice < 0) return;
        if (choice == 0) choose_snes_contrast();
        else if (choice == 1) choose_snes_brightness();
        else if (choice == 2) choose_nes_option("GREYS", "nes_greys", &nes_greys, grey_labels, grey_values, 2);
        else if (choice == 3) choose_nes_option("DARKNESS", "nes_dark", &nes_dark, dark_labels, dark_values, 4);
        else choose_nes_option("EVEN STRETCH", "nes_even", &nes_even, even_labels, even_values, 2);
    }
}

/* BATTERY page: level, time left (or until full), voltage and temperature.
 * Refreshes itself every 20 s while open; any tap or button goes back. */
static void battery_page(void)
{
    int shown_pct = -2, shown_min = -2; bool shown_usb = false;
    input_wait_release(); input_clear_events();
    uint32_t seq = 0; int tx, ty;
    (void)sticky_touch_tap_position(&seq, &tx, &ty);
    while (!screen_failed()) {
        bool to_full = false;
        const int pct = battery_percent(), mins = battery_minutes(&to_full);
        const bool usb = battery_on_usb();
        if (pct != shown_pct || mins != shown_min || usb != shown_usb) {
            char big[16], l1[48], l2[48], t[24];
            if (pct < 0) snprintf(big, sizeof big, "--%%"); else snprintf(big, sizeof big, "%d%%", pct);
            if (mins >= 60) snprintf(t, sizeof t, "%d H %02d MIN", mins / 60, mins % 60);
            else snprintf(t, sizeof t, "%d MIN", mins);
            if (usb && pct >= 100) snprintf(l1, sizeof l1, "FULLY CHARGED");
            else if (usb && mins >= 0) snprintf(l1, sizeof l1, "FULL IN %s", t);
            else if (usb) snprintf(l1, sizeof l1, "CHARGING...");
            else if (mins >= 0) snprintf(l1, sizeof l1, "ABOUT %s LEFT", t);
            else snprintf(l1, sizeof l1, "WORKING OUT TIME LEFT...");
            const int mv = battery_millivolts(), tc = battery_temperature_c10();
            char v[16] = "", c[16] = "";
            if (mv > 0) snprintf(v, sizeof v, "%d.%02d V", mv / 1000, (mv % 1000) / 10);
            if (tc > -1000) snprintf(c, sizeof c, "%d.%d C", tc / 10, (tc < 0 ? -tc : tc) % 10);
            snprintf(l2, sizeof l2, "%s%s%s", v, v[0] && c[0] ? "   " : "", c);
            screen_draw_battery(screen_panel(), pct, usb, big, l1, l2);
            if (!screen_present(true)) return;
            shown_pct = pct; shown_min = mins; shown_usb = usb;
        }
        for (int i = 0; i < 250; ++i) {   /* 5 s between checks */
            if (input_hardware_event() || (input_buttons() & (GB_BTN_A | GB_BTN_B)) ||
                sticky_touch_tap_position(&seq, &tx, &ty)) { input_wait_release(); return; }
            if (screen_service() < 0) return;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

/* Super Nintendo: AUTO spreads each scene's own dark-to-light range over the 4 shades. */
static void choose_snes_contrast(void)
{
    static const char *labels[] = {"AUTO (DEFAULT)", "NORMAL"};
    unsigned selected = snes_contrast ? 0 : 1;
    int choice = menu_choose("SNES CONTRAST", "SUPER NINTENDO GAMES ONLY", labels, 2, &selected, NULL);
    if (choice < 0) return;
    const uint8_t next = choice == 0 ? 1 : 0;
    if (save_value("snes_ctr", next, snes_contrast) != ESP_OK) {
        menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
        return;
    }
    snes_contrast = next;
    snes_set_auto_contrast(snes_contrast);
}

static void choose_picture(void)
{
    static const char *labels[] = {"CLUSTER (DEFAULT)", "FINE", "ORIGINAL"};
    static const uint8_t values[] = {2, 1, 0};
    unsigned selected = 0;
    for (unsigned i = 0; i < 3; ++i) if (values[i] == picture) selected = i;
    int choice = menu_choose("PICTURE", "HOW GREYS ARE DRAWN", labels, 3, &selected, NULL);
    if (choice < 0) return;
    if (save_value("picture", values[choice], picture) != ESP_OK) {
        menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
        return;
    }
    picture = values[choice];
    apply_picture();
}

static void choose_trail(void)
{
    static const char *labels[] = {"BOTH SIDES (DEFAULT)", "ON", "STRONG", "OFF"};
    static const uint8_t values[] = {3, 1, 2, 0};
    unsigned selected = 0;
    for (unsigned i = 0; i < 4; ++i) if (values[i] == trail) selected = i;
    int choice = menu_choose("TRAIL FIX", "CLEANER PICTURE BEHIND SPRITES", labels, 4, &selected, NULL);
    if (choice < 0) return;
    if (save_value("trailfix", values[choice], trail) != ESP_OK) {
        menu_notice("SETTINGS ERROR", "COULD NOT SAVE SETTING", "PREVIOUS VALUE KEPT");
        return;
    }
    trail = values[choice];
    apply_trail();
}

/* "3.1 MB" / "14.9 GB" */
static void size_text(char *out, size_t n, uint64_t bytes)
{
    if (bytes < 1024 * 1024) { snprintf(out, n, "%u KB", (unsigned)((bytes + 1023) / 1024)); return; }
    const uint64_t mb10 = bytes * 10 / (1024 * 1024);
    if (mb10 >= 10240) snprintf(out, n, "%u.%u GB", (unsigned)(mb10 / 10240), (unsigned)(mb10 % 10240 * 10 / 10240));
    else snprintf(out, n, "%u.%u MB", (unsigned)(mb10 / 10), (unsigned)(mb10 % 10));
}

/* ---- SCREENSHOTS: view the pictures saved from the pause menu ---- */
typedef struct { char path[96]; time_t when; } shot_t;
static int shot_newest_first(const void *a, const void *b)
{
    const shot_t *x = a, *y = b;
    if (x->when != y->when) return x->when < y->when ? 1 : -1;
    return strcmp(y->path, x->path);
}

/* Our own 160x144 4-shade BMP -> 320x288 picture (2x2 dots per pixel). */
static bool load_shot(const char *path, uint8_t *bits)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t h[70];
    bool ok = fread(h, 1, sizeof h, f) == sizeof h && h[0] == 'B' && h[1] == 'M' &&
              h[18] == 160 && h[19] == 0 && h[22] == 144 && h[23] == 0 && h[28] == 8;
    const unsigned offset = h[10] | h[11] << 8;
    if (ok) ok = fseek(f, (long)offset, SEEK_SET) == 0;
    memset(bits, 0, 320 / 8 * 288);
    static const uint8_t dots[4][4] = {{0,0,0,0},{1,0,0,0},{1,0,0,1},{1,1,1,1}};
    uint8_t row[160];
    for (int y = 143; ok && y >= 0; --y) {   /* bottom-up rows */
        ok = fread(row, 1, sizeof row, f) == sizeof row;
        for (unsigned x = 0; ok && x < 160; ++x)
            for (unsigned k = 0; k < 4; ++k) if (dots[row[x] & 3][k]) {
                const unsigned X = x * 2 + (k & 1), Y = (unsigned)y * 2 + (k >> 1);
                bits[Y * 40 + X / 8] |= (uint8_t)(0x80u >> (X & 7));
            }
    }
    fclose(f);
    return ok;
}

static void screenshots_page(void)
{
    screen_prompt("SCREENSHOTS", "LOOKING...");
    const bool card = game_storage_card_hold(true);
    enum { MAX_SHOTS = 64 };
    shot_t *list = heap_caps_calloc(MAX_SHOTS, sizeof *list, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *pic = heap_caps_malloc(320 / 8 * 288, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    unsigned count = 0;
    static const char *const dirs[] = {"/sdcard/screenshots", "/games/shots"};
    for (unsigned d = 0; list && d < 2; ++d) {
        if (d == 0 && !card) continue;
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir)) && count < MAX_SHOTS) {
            const char *dot = strrchr(e->d_name, '.');
            if (e->d_name[0] == '.' || !dot || strcasecmp(dot, ".bmp")) continue;
            if (snprintf(list[count].path, sizeof list[count].path, "%s/%s", dirs[d], e->d_name) >= (int)sizeof list[count].path) continue;
            struct stat st;
            list[count].when = stat(list[count].path, &st) == 0 ? st.st_mtime : 0;
            ++count;
        }
        closedir(dir);
    }
    if (!list || !pic || !count) {
        game_storage_card_hold(false);
        heap_caps_free(list); heap_caps_free(pic);
        const char *items[] = {MENU_BACK};
        unsigned sel = 0;
        (void)menu_choose("NO SCREENSHOTS", "\x02" "NO SCREENSHOTS YET", items, 1, &sel, NULL);
        return;
    }
    qsort(list, count, sizeof *list, shot_newest_first);
    ESP_LOGI(TAG, "PLAYER_SCREENSHOTS,count,%u,card,%d", count, card);
    unsigned i = 0;
    bool redraw = true;
    input_wait_release(); input_clear_events();
    uint32_t seq = 0; int tx, ty;
    (void)sticky_touch_tap_position(&seq, &tx, &ty);
    uint8_t held = input_buttons();
    while (!screen_failed()) {
        if (redraw) {
            char caption[128];
            const char *name = strrchr(list[i].path, '/');
            snprintf(caption, sizeof caption, "%u / %u   %s", i + 1, count, name ? name + 1 : list[i].path);
            char *dot = strrchr(caption, '.'); if (dot) *dot = 0;
            const bool have = load_shot(list[i].path, pic);
            screen_draw_viewer(screen_panel(), have ? caption : "CANNOT READ THIS PICTURE", i > 0, i + 1 < count);
            if (have) ssd1681_set_overlay(pic, 320, 288, 40, 4);
            const bool ok = screen_present(true);
            if (!ok) break;
            redraw = false;
        }
        int step = 0; bool leave = false;
        if (sticky_touch_tap_position(&seq, &tx, &ty)) {
            const int cx = (tx - 40) / 2, cy = (ty - 80) / 2;
            if (cy >= 160 && cy <= 199) {
                if (cx < 67) step = -1; else if (cx > 133) step = 1; else leave = true;
            } else if (cy >= 0 && cy < 150) step = cx < 100 ? -1 : 1;   /* tap the picture's left/right half */
        }
        const unsigned hw = input_hardware_event();
        const uint8_t raw = input_buttons(), pressed = raw & (uint8_t)~held;
        held = raw;
        if (hw == INPUT_NEXT || (pressed & (GB_BTN_RIGHT | GB_BTN_A))) step = 1;
        if (hw == INPUT_PREVIOUS || (pressed & GB_BTN_LEFT)) step = -1;
        if (hw == INPUT_BACK || hw == INPUT_SELECT || (pressed & GB_BTN_B)) leave = true;
        if (leave) { sound_play(SOUND_BACK); break; }
        if (step < 0 && i > 0) { --i; redraw = true; sound_play(SOUND_MOVE); }
        else if (step > 0 && i + 1 < count) { ++i; redraw = true; sound_play(SOUND_MOVE); }
        if (!redraw) { if (screen_service() < 0) break; vTaskDelay(pdMS_TO_TICKS(20)); }
    }
    ssd1681_set_overlay(NULL, 0, 0, 0, 0);
    game_storage_card_hold(false);
    heap_caps_free(list); heap_caps_free(pic);
    input_wait_release();
}

static void storage_page(void)
{
    screen_prompt("STORAGE", "CHECKING...");
    game_storage_space_t sp;
    game_storage_space(&sp, true);
    /* "1.1 MB USED - 14.8 GB FREE"; the bar never looks empty when something is stored. */
    char u[16], f[16], line1[48], line2[48];
    const uint64_t used1b = sp.sticky_total > sp.sticky_free ? sp.sticky_total - sp.sticky_free : 0;
    size_text(u, sizeof u, used1b); size_text(f, sizeof f, sp.sticky_free);
    snprintf(line1, sizeof line1, "%s USED - %s FREE", u, f);
    unsigned used1 = sp.sticky_total ? (unsigned)(used1b * 100 / sp.sticky_total) : 0;
    if (used1b && used1 < 2) used1 = 2;
    int used2 = -1;
    if (sp.card && sp.card_total) {
        const uint64_t used2b = sp.card_total > sp.card_free ? sp.card_total - sp.card_free : 0;
        size_text(u, sizeof u, used2b); size_text(f, sizeof f, sp.card_free);
        snprintf(line2, sizeof line2, "%s USED - %s FREE", u, f);
        used2 = (int)(used2b * 100 / sp.card_total);
        if (used2b && used2 < 2) used2 = 2;
    } else snprintf(line2, sizeof line2, "NO CARD");
    screen_draw_storage(screen_panel(), "STICKY", line1, used1, "MEMORY CARD", line2, used2);
    if (!screen_present(true)) return;
    /* Any tap or button goes back. */
    input_wait_release(); input_clear_events();
    uint32_t seq = 0; int tx, ty;
    (void)sticky_touch_tap_position(&seq, &tx, &ty);
    while (!screen_failed() && !input_hardware_event() && !(input_buttons() & (GB_BTN_A | GB_BTN_B)) &&
           !sticky_touch_tap_position(&seq, &tx, &ty)) vTaskDelay(pdMS_TO_TICKS(20));
    input_wait_release();
}

static volatile bool format_done;
static volatile esp_err_t format_result;
static unsigned format_gb10;
static void format_task(void *arg)
{
    format_result = game_storage_card_format(&format_gb10);
    format_done = true;
    vTaskDelete(NULL);
}

static void format_result_screen(const char *title, const char *line)
{
    const char *items[] = {MENU_BACK};
    unsigned selected = 0;
    (void)menu_choose(title, line, items, 1, &selected, NULL);
}

static void format_card(void)
{
    if (!menu_confirm_labels("FORMAT MEMORY CARD", "ERASES EVERYTHING ON THE CARD", "CANCEL", "FORMAT")) return;
    screen_draw_progress(screen_panel(), "FORMATTING CARD", "PLEASE WAIT", "", 0);
    screen_present(true);
    format_done = false; format_gb10 = 0;
    if (xTaskCreate(format_task, "sd_format", 6144, NULL, 4, NULL) != pdPASS) {
        format_result_screen("FORMAT FAILED", "NOT ENOUGH MEMORY");
        return;
    }
    /* FatFs gives no progress, so estimate from the card size: about 1 s per GB
     * here (16 GB took 15.5 s). Hold at 95% until it really finishes. */
    const int64_t t0 = esp_timer_get_time();
    unsigned shown = 0;
    while (!format_done) {
        vTaskDelay(pdMS_TO_TICKS(250));
        const unsigned mb = game_storage_card_format_mb();
        if (!mb) continue;
        const int64_t est_ms = mb + 2000;
        const int64_t ms = (esp_timer_get_time() - t0) / 1000;
        unsigned pct = (unsigned)(ms * 100 / est_ms);
        if (pct > 95) pct = 95;
        if (pct >= shown + 5 && !format_done) {
            char size[32];
            snprintf(size, sizeof size, "%u.%u GB CARD", mb / 1024, (mb % 1024) * 10 / 1024);
            screen_draw_progress(screen_panel(), "FORMATTING CARD", "PLEASE WAIT", size, pct);
            screen_present(true);
            shown = pct;
        }
    }
    if (format_result == ESP_ERR_NOT_FOUND) { format_result_screen("NO MEMORY CARD", "INSERT A CARD AND TRY AGAIN"); return; }
    if (format_result != ESP_OK) { format_result_screen("FORMAT FAILED", "THE CARD COULD NOT BE FORMATTED"); return; }
    screen_draw_progress(screen_panel(), "FORMATTING CARD", "DONE", "", 100);
    screen_present(true);
    char line[40];
    snprintf(line, sizeof line, "%u.%u GB, READY FOR GAMES", format_gb10 / 10, format_gb10 % 10);
    format_result_screen("CARD FORMATTED", line);
}

/* COPY TO CARD: games, saves, checkpoints, covers and screenshots from the Sticky to the card. */
static volatile bool copy_finished;
static volatile esp_err_t copy_result;
static unsigned copy_copied, copy_same, copy_failed;
static void copy_task(void *arg)
{
    copy_result = game_storage_copy_to_card(&copy_copied, &copy_same, &copy_failed);
    copy_finished = true;
    vTaskDelete(NULL);
}

static void copy_to_card(void)
{
    if (!menu_confirm_labels("COPY TO CARD", "GAMES AND SAVES TO THE MEMORY CARD", "CANCEL", "COPY")) return;
    screen_draw_progress(screen_panel(), "COPYING TO CARD", "PLEASE WAIT", "", 0);
    screen_present(true);
    copy_finished = false;
    if (xTaskCreate(copy_task, "sd_copy", 8192, NULL, 4, NULL) != pdPASS) {
        format_result_screen("COPY FAILED", "NOT ENOUGH MEMORY");
        return;
    }
    unsigned shown = 0;
    char last[GAME_NAME_BYTES] = "";
    while (!copy_finished) {
        vTaskDelay(pdMS_TO_TICKS(250));
        unsigned done, total; char name[GAME_NAME_BYTES];
        game_storage_copy_progress(&done, &total, name, sizeof name);
        if (!total) continue;
        const unsigned pct = done * 100 / total;
        if ((pct >= shown + 5 || strcmp(name, last) != 0) && !copy_finished) {
            char count[32];
            snprintf(count, sizeof count, "%u OF %u", done + (done < total), total);
            screen_draw_progress(screen_panel(), "COPYING TO CARD", count, name, pct);
            screen_present(true);
            shown = pct; snprintf(last, sizeof last, "%s", name);
        }
    }
    if (copy_result == ESP_ERR_NOT_FOUND) { format_result_screen("NO MEMORY CARD", "INSERT A CARD AND TRY AGAIN"); return; }
    screen_draw_progress(screen_panel(), "COPYING TO CARD", "DONE", "", 100);
    screen_present(true);
    char line[48];
    snprintf(line, sizeof line, "%u COPIED, %u ALREADY THERE", copy_copied, copy_same);
    if (copy_failed) {
        snprintf(line, sizeof line, "%u COPIED, %u FAILED", copy_copied, copy_failed);
        format_result_screen("COPY INCOMPLETE", line);
    } else format_result_screen("COPY DONE", line);
}

void settings_ui_open(void)
{
    unsigned selected = 0;
    while (!screen_failed()) {
        char lift_label[24], picture_label[24], trail_label[24], snes_label[28];
        snprintf(snes_label, sizeof snes_label, "NES AND SNES PICTURE");
        snprintf(trail_label, sizeof trail_label, "TRAIL FIX: %s", trail_names[trail]);
        snprintf(picture_label, sizeof picture_label, "PICTURE: %s", picture_names[picture]);
        snprintf(lift_label, sizeof lift_label, "GBC LIGHT: %u", cgb_lift);
        const char *items[] = {picture_label, trail_label, lift_label, snes_label, "FPS", "EXTRAS", "SCREENSHOTS",
                               "STORAGE", "COPY TO CARD", "BATTERY", "FORMAT MEMORY CARD", "UPDATE FIRMWARE"};
        int choice = menu_choose("SETTINGS", "", items, 12, &selected, NULL);
        if (choice < 0) return;
        if (choice == 0) choose_picture();
        else if (choice == 1) choose_trail();
        else if (choice == 2) choose_cgb_lift();
        else if (choice == 3) snes_picture_menu();
        else if (choice == 4) toggle_fps();
        else if (choice == 5) extras_menu();
        else if (choice == 6) screenshots_page();
        else if (choice == 7) storage_page();
        else if (choice == 8) copy_to_card();
        else if (choice == 9) battery_page();
        else if (choice == 10) format_card();
        else upload_mode_firmware();
    }
}
