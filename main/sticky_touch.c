#include "sticky_touch.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gb_emulator.h"
#include "input.h"

enum {
    PIN_TOUCH_SCL = 2,
    PIN_TOUCH_SDA = 3,
    PIN_TOUCH_INT = 21,
    PIN_TOUCH_RST = 41,
    PIN_TOUCH_EN = 42,
    GT911_PRIMARY = 0x5d,
    GT911_ALTERNATE = 0x14,
    REG_CONFIG = 0x8047,
    REG_ID = 0x8140,
    REG_STATUS = 0x814e,
    REG_POINTS = 0x814f,
};

static const char *TAG = "sticky_touch";
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t device;
static uint16_t sensor_x = 480;
static uint16_t sensor_y = 800;
static bool swap_axes;
static _Atomic uint8_t buttons;
static _Atomic uint32_t reports;
static _Atomic uint32_t taps;   /* finger-down events anywhere on screen */
static bool touching;
static _Atomic uint32_t tap_xy;   /* portrait x<<16 | y of the latest finger-down */
static _Atomic bool snes_layout;
static _Atomic uint8_t snes_extra;   /* STICKY_SNES_* held right now */

static bool read_regs(uint16_t reg, void *data, size_t len)
{
    const uint8_t address[2] = {(uint8_t)(reg >> 8), (uint8_t)reg};
    return device &&
           i2c_master_transmit_receive(device, address, sizeof(address),
                                       data, len, 20) == ESP_OK;
}

static bool write_reg(uint16_t reg, uint8_t value)
{
    const uint8_t data[3] = {(uint8_t)(reg >> 8), (uint8_t)reg, value};
    return device && i2c_master_transmit(device, data, sizeof(data), 20) == ESP_OK;
}

static esp_err_t attach(uint8_t address)
{
    i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(bus, &config, &device);
}

static int map_coord(uint16_t value, uint16_t maximum, int output)
{
    if (!maximum) return 0;
    int mapped = (int)(((uint32_t)value * (uint32_t)output) / maximum);
    if (mapped < 0) return 0;
    return mapped >= output ? output - 1 : mapped;
}

/* Matches draw_touch_controller() in ssd1677_compat.c (portrait 480x800).
 * Hit areas are a little larger than the drawings. */
/* Touch areas for the Game Boy-style controller drawn from pad_bitmap.h.
 * Areas are much bigger than the drawings so near-misses still count.
 *   D-pad  : left box (x < 232), 8 directions around centre (118, 598)
 *   A / B  : right box, split across the line between B (300, 640) and A (408, 575);
 *            a narrow band in the middle presses A and B together
 *   SELECT / START : bottom strip (y >= 702, x >= 150), split at x = 265
 * The sensor does not respond near the bottom edge (y > ~770). */
/* MENU pill above the controller (centre 240, 470): opens the pause menu in a game. */
static bool point_is_menu(int x, int y) { return y >= 450 && y < 490 && x >= 175 && x < 305; }

static uint8_t point_buttons(int x, int y)
{
    if (y < 450 || point_is_menu(x, y)) return 0;
    if (y >= 702 && x >= 150) return x < 265 ? GB_BTN_SELECT : GB_BTN_START;
    if (x < 232) {
        const int dx = x - 118, dy = y - 598;
        if (dx * dx + dy * dy < 16 * 16) return 0;
        uint8_t b = 0;
        /* Diagonal when the angle is between 22.5 and 67.5 degrees (tan 22.5 ~ 0.414). */
        if (abs(dx) * 1000 > abs(dy) * 414) b |= dx < 0 ? GB_BTN_LEFT : GB_BTN_RIGHT;
        if (abs(dy) * 1000 > abs(dx) * 414) b |= dy < 0 ? GB_BTN_UP : GB_BTN_DOWN;
        return b;
    }
    /* Position along B -> A (0 at B, 1000 at A). */
    const int vx = 408 - 300, vy = 575 - 640;
    const int t = ((x - 300) * vx + (y - 640) * vy) * 1000 / (vx * vx + vy * vy);
    if (t > 580) return GB_BTN_A;
    if (t < 420) return GB_BTN_B;
    return GB_BTN_A | GB_BTN_B;
}

/* Super Nintendo layout (tools/make_pad_bitmap.py --snes): L (62, 470) and R (418, 470)
 * pills either side of MENU; X (360, 522), Y (290, 592), A (430, 592), B (360, 662).
 * Right of the D-pad the nearest face button wins; a touch about halfway between two
 * neighbours presses both (e.g. B + Y). D-pad, SELECT and START are as before. */
static uint8_t point_buttons_snes(int x, int y, uint8_t *extra)
{
    if (y < 450) return 0;
    if (y < 490) {
        if (x < 175) *extra |= STICKY_SNES_L;
        else if (x >= 305) *extra |= STICKY_SNES_R;
        return 0;
    }
    if (y >= 702 && x >= 150) return x < 265 ? GB_BTN_SELECT : GB_BTN_START;
    if (x < 232) return point_buttons(x, y);
    static const struct { int x, y; uint8_t gb, extra; } face[4] = {
        {360, 522, 0, STICKY_SNES_X}, {290, 592, 0, STICKY_SNES_Y},
        {430, 592, GB_BTN_A, 0}, {360, 662, GB_BTN_B, 0},
    };
    int d[4], best = 0;
    for (int i = 0; i < 4; ++i) {
        const int dx = x - face[i].x, dy = y - face[i].y;
        d[i] = dx * dx + dy * dy;
        if (d[i] < d[best]) best = i;
    }
    uint8_t b = face[best].gb;
    *extra |= face[best].extra;
    for (int i = 0; i < 4; ++i) {   /* near the middle between two buttons: both */
        if (i == best) continue;
        const int dx = face[i].x - face[best].x, dy = face[i].y - face[best].y;
        if (dx * dx + dy * dy < 110 * 110 && d[i] * 10 < d[best] * 16) { b |= face[i].gb; *extra |= face[i].extra; }
    }
    return b;
}

void sticky_touch_set_snes(bool snes) { atomic_store(&snes_layout, snes); atomic_store(&snes_extra, 0); }
uint8_t sticky_touch_snes_extra(void) { return atomic_load(&snes_extra); }

static unsigned i2c_failures, last_x, last_y;

static void poll_touch(void)
{
    uint8_t status = 0;
    if (!read_regs(REG_STATUS, &status, 1)) {
        /* Diagnostics: a stuck touch bus shows up as a run of failures. */
        if (++i2c_failures % 100 == 1) ESP_LOGW(TAG, "TOUCH_I2C_FAIL,count,%u", i2c_failures);
        return;
    }
    if (!(status & 0x80u)) return;
    const unsigned count = status & 7u;
    uint8_t next = 0, extra = 0;
    const bool snes = atomic_load(&snes_layout);
    if (count && count <= 5) {
        uint8_t points[5 * 8] = {0};
        if (read_regs(REG_POINTS, points, count * 8)) {
            for (unsigned i = 0; i < count; ++i) {
                const uint8_t *point = points + i * 8;
                const uint16_t raw_x = (uint16_t)(point[1] | (point[2] << 8));
                const uint16_t raw_y = (uint16_t)(point[3] | (point[4] << 8));
                const int x = swap_axes
                                  ? map_coord(raw_y, sensor_y, 480)
                                  : map_coord(raw_x, sensor_x, 480);
                const int mapped_y = swap_axes
                                         ? map_coord(raw_x, sensor_x, 800)
                                         : map_coord(raw_y, sensor_y, 800);
                next |= snes ? point_buttons_snes(x, 799 - mapped_y, &extra) : point_buttons(x, 799 - mapped_y);
                last_x = (unsigned)x; last_y = (unsigned)(799 - mapped_y);
            }
        }
    }
    const bool down = count && count <= 5;
    if (down && !touching) {
        atomic_store(&tap_xy, (last_x << 16) | (last_y & 0xffff));
        atomic_fetch_add(&taps, 1);
        ESP_LOGI(TAG, "TOUCH_DOWN,x,%u,y,%u,count,%u,buttons,0x%02x", last_x, last_y, count, next);
        if (input_is_gameplay() && point_is_menu((int)last_x, (int)last_y)) input_inject_event(INPUT_BACK);
    }
    touching = down;
    write_reg(REG_STATUS, 0);
    const uint8_t old = atomic_exchange(&buttons, next);
    const uint8_t old_extra = atomic_exchange(&snes_extra, extra);
    if (old != next || old_extra != extra) atomic_fetch_add(&reports, 1);
}

static void touch_task(void *unused)
{
    (void)unused;
    for (;;) {
        poll_touch();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

esp_err_t sticky_touch_start(void)
{
    gpio_set_direction(PIN_TOUCH_RST, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_TOUCH_EN, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_TOUCH_EN, 1);
    /* The Sticky's touch rail needs to settle before the GT911 reset/address
     * selection sequence. */
    vTaskDelay(pdMS_TO_TICKS(250));
    gpio_set_level(PIN_TOUCH_RST, 0);
    gpio_set_direction(PIN_TOUCH_INT, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_TOUCH_INT, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(PIN_TOUCH_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(56));
    gpio_set_direction(PIN_TOUCH_INT, GPIO_MODE_INPUT);

    i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_TOUCH_SDA,
        .scl_io_num = PIN_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_config, &bus);
    if (err != ESP_OK) return err;
    uint8_t address = GT911_PRIMARY;
    if (i2c_master_probe(bus, address, 20) != ESP_OK) {
        address = GT911_ALTERNATE;
        if (i2c_master_probe(bus, address, 20) != ESP_OK) return ESP_ERR_NOT_FOUND;
    }
    ESP_RETURN_ON_ERROR(attach(address), TAG, "attach touch controller");

    uint8_t id[4] = {0};
    uint8_t config[5] = {0};
    if (read_regs(REG_ID, id, sizeof(id)) &&
        read_regs(REG_CONFIG, config, sizeof(config))) {
        const uint16_t sx = (uint16_t)(config[1] | (config[2] << 8));
        const uint16_t sy = (uint16_t)(config[3] | (config[4] << 8));
        if (sx) sensor_x = sx;
        if (sy) sensor_y = sy;
        swap_axes = sensor_x > sensor_y;
        ESP_LOGI(TAG, "GT911 %.4s at 0x%02x, %ux%u%s", id, address,
                 sensor_x, sensor_y, swap_axes ? " swapped" : "");
    }
    write_reg(REG_STATUS, 0);
    return xTaskCreate(touch_task, "sticky_touch", 3072, NULL, 3, NULL) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}

/* Remote-control (remote.c) presses, OR'd into real touches until they expire. */
static _Atomic uint8_t injected;
static _Atomic uint32_t injected_until; /* ms since boot */

void sticky_touch_inject(uint8_t mask, unsigned ms)
{
    atomic_store(&injected_until, (uint32_t)(esp_timer_get_time() / 1000) + ms);
    atomic_store(&injected, mask);
    atomic_fetch_add(&reports, 1);
}

void sticky_touch_inject_tap(void)
{
    atomic_fetch_add(&taps, 1);
}

uint8_t sticky_touch_buttons(void)
{
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    uint8_t extra = (int32_t)(atomic_load(&injected_until) - now) > 0 ? atomic_load(&injected) : 0;
    return atomic_load(&buttons) | extra;
}

uint32_t sticky_touch_taps(void)
{
    return atomic_load(&taps);
}

uint32_t sticky_touch_reports(void)
{
    return atomic_load(&reports);
}

bool sticky_touch_tap_position(uint32_t *seq, int *x, int *y)
{
    const uint32_t now = atomic_load(&taps);
    if (now == *seq) return false;
    *seq = now;
    const uint32_t xy = atomic_load(&tap_xy);
    *x = (int)(xy >> 16); *y = (int)(xy & 0xffff);
    return true;
}
