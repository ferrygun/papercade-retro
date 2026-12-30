#include "battery.h"

#include <stdbool.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ssd1681_fast.h"
#include "esp_timer.h"
#include <stdio.h>

/* Same parts and registers as the Sticky Snap firmware (power.cpp). */
enum {
    PIN_SENSOR_SCL = 0, PIN_SENSOR_SDA = 1,
    PIN_EXTERNAL_POWER = 9,     /* high when USB power is present */
    PIN_CHARGE_STATE = 40,      /* low while charging */
    GAUGE_ADDR = 0x55,
    REG_VOLTAGE = 0x08, REG_CURRENT = 0x0C, REG_REMAINING = 0x10, REG_FULL = 0x12, REG_SOC = 0x2C,
    REG_AVG_CURRENT = 0x14, REG_TIME_TO_EMPTY = 0x16, REG_TIME_TO_FULL = 0x18,   /* BQ27220, minutes */
    POLL_MS = 20000,
};

static const char *TAG = "battery";
static i2c_master_dev_handle_t gauge, clock_chip, thermo;
static volatile int last_pct = -1, temp_c10 = -1000;   /* temperature in 0.1 C; -1000 = unknown */
static volatile bool last_usb, critical;
static volatile int est_minutes = -1, last_mv = -1, avg_ma;   /* time left / to full, -1 = unknown */
static volatile bool est_to_full;

int battery_percent(void) { return last_pct; }
bool battery_critical(void) { return critical; }
bool battery_on_usb(void) { return last_usb; }
int battery_temperature_c10(void) { return temp_c10; }
int battery_minutes(bool *to_full) { if (to_full) *to_full = est_to_full; return est_minutes; }
int battery_millivolts(void) { return last_mv; }
int battery_average_ma(void) { return avg_ma; }

/* SHT40 temperature sensor (address 0x44): measure, wait, read 6 bytes. */
static void read_temperature(void)
{
    if (!thermo) return;
    const uint8_t cmd = 0xFD;   /* high precision */
    uint8_t r[6];
    if (i2c_master_transmit(thermo, &cmd, 1, 50) != ESP_OK) return;
    vTaskDelay(pdMS_TO_TICKS(12));
    if (i2c_master_receive(thermo, r, sizeof r, 50) != ESP_OK) return;
    const unsigned raw = (unsigned)r[0] << 8 | r[1];
    temp_c10 = -450 + (int)(1750u * raw / 65535u);
}

/* ---- PCF8563 clock chip (same I2C bus, address 0x51) ----------------------
 * Keeps time through restarts, updates and sleep on its own crystal. The phone
 * sets it on the ADD GAMES page; every boot copies it to the system clock,
 * which game clocks (Pokemon) follow. Times are stored as UTC. */
enum { CLOCK_ADDR = 0x51 };
static uint8_t bcd(unsigned v) { return (uint8_t)((v / 10) << 4 | (v % 10)); }
static unsigned unbcd(uint8_t v) { return (v >> 4) * 10u + (v & 15u); }

void clock_chip_save(time_t t)
{
    if (!clock_chip || t < 1700000000) return;
    struct tm u; gmtime_r(&t, &u);
    const uint8_t frame[10] = {0x00, 0x00, 0x00,   /* from register 0: control 1, control 2 */
        bcd((unsigned)u.tm_sec), bcd((unsigned)u.tm_min), bcd((unsigned)u.tm_hour), bcd((unsigned)u.tm_mday),
        (uint8_t)u.tm_wday, (uint8_t)(bcd((unsigned)u.tm_mon + 1) | (u.tm_year >= 100 ? 0x80 : 0)),
        bcd((unsigned)(u.tm_year % 100))};
    const esp_err_t e = i2c_master_transmit(clock_chip, frame, sizeof frame, 50);
    ESP_LOGI(TAG, "CLOCK_CHIP_SAVED,epoch,%lld,result,%s", (long long)t, esp_err_to_name(e));
}

static void clock_chip_load(void)
{
    uint8_t reg = 0x02, r[7];
    if (!clock_chip || i2c_master_transmit_receive(clock_chip, &reg, 1, r, sizeof r, 50) != ESP_OK) {
        ESP_LOGW(TAG, "CLOCK_CHIP_MISSING");
        return;
    }
    const time_t before = time(NULL);
    if (r[0] & 0x80) {   /* "voltage low": the chip lost power, its time is not trustworthy */
        ESP_LOGI(TAG, "CLOCK_CHIP_NOT_SET,system,%lld", (long long)before);
        return;
    }
    struct tm u = {0};
    u.tm_sec = (int)unbcd(r[0] & 0x7f); u.tm_min = (int)unbcd(r[1] & 0x7f); u.tm_hour = (int)unbcd(r[2] & 0x3f);
    u.tm_mday = (int)unbcd(r[3] & 0x3f); u.tm_mon = (int)unbcd(r[5] & 0x1f) - 1;
    u.tm_year = (int)unbcd(r[6]) + ((r[5] & 0x80) ? 100 : 0);
    const time_t t = mktime(&u);   /* no TZ set: mktime works in UTC */
    if (t < 1700000000) { ESP_LOGI(TAG, "CLOCK_CHIP_BAD,epoch,%lld", (long long)t); return; }
    struct timeval tv = {.tv_sec = t, .tv_usec = 0};
    settimeofday(&tv, NULL);
    /* "drift" = how far the sleep timer wandered from the chip (useful for testing). */
    ESP_LOGI(TAG, "CLOCK_CHIP_LOADED,epoch,%lld,system_was,%lld,drift_s,%lld", (long long)t, (long long)before,
             before > 1700000000 ? (long long)(before - t) : 0LL);
}

static bool read_word(uint8_t reg, uint16_t *value)
{
    uint8_t raw[2];
    if (!gauge || i2c_master_transmit_receive(gauge, &reg, 1, raw, sizeof raw, 50) != ESP_OK) return false;
    *value = (uint16_t)(raw[0] | raw[1] << 8);
    return true;
}

static int voltage_percent(unsigned mv)
{
    static const unsigned short curve[][2] = {
        {3300, 0}, {3500, 5}, {3600, 12}, {3700, 25}, {3800, 45},
        {3900, 65}, {4000, 82}, {4100, 94}, {4200, 100},
    };
    if (mv <= curve[0][0]) return 0;
    for (unsigned i = 1; i < sizeof curve / sizeof curve[0]; ++i)
        if (mv <= curve[i][0])
            return curve[i - 1][1] + (int)((mv - curve[i - 1][0]) * (curve[i][1] - curve[i - 1][1]) /
                                           (curve[i][0] - curve[i - 1][0]));
    return 100;
}

enum { HIST = 32 };
static struct { uint32_t t; int8_t pct; bool pin, usb, chg; int16_t ma, est; } hist[HIST];
static unsigned hist_n;
void battery_print_history(void)
{
    const unsigned n = hist_n < HIST ? hist_n : HIST;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned k = (hist_n - n + i) % HIST;
        printf("RC_BATT,%u,s,%u,pct,%d,pin,%d,usb,%d,chg,%d,ma,%d,est,%d\n", i, (unsigned)hist[k].t, hist[k].pct,
               hist[k].pin, hist[k].usb, hist[k].chg, hist[k].ma, hist[k].est);
    }
    printf("RC_BATT_END,%u\n", n);
}

static void read_battery(int *percent, bool *usb, bool *charging)
{
    *usb = gpio_get_level(PIN_EXTERNAL_POWER) != 0;
    *charging = *usb && gpio_get_level(PIN_CHARGE_STATE) == 0;
    uint16_t soc = 0, mv = 0, raw_current = 0, remaining = 0, full = 0;
    const bool have_soc = read_word(REG_SOC, &soc) && soc <= 100;
    const bool have_mv = read_word(REG_VOLTAGE, &mv) && mv >= 2500 && mv <= 4500;
    const bool have_current = read_word(REG_CURRENT, &raw_current);
    const bool pin_usb = *usb;
    /* The power pin can read "plugged in" while the cable is out. If the battery is
     * clearly being drained, it is not on USB, whatever the pin says. (On battery
     * this made the charging bolt and the time left flicker on and off.) */
    if (have_current && *usb && (int16_t)raw_current < -30) { *usb = false; *charging = false; }
    if (have_current && *usb && (int16_t)raw_current > 20) *charging = true;
    int pct = have_soc ? soc : -1;
    if (read_word(REG_REMAINING, &remaining) && read_word(REG_FULL, &full) &&
        full >= 100 && full <= 5000 && remaining <= full + full / 5) {
        int cap = (int)((remaining * 100u + full / 2u) / full);
        if (cap > 100) cap = 100;
        pct = (pct < 0 || abs(cap - pct) > 10) ? cap : (pct * 2 + cap) / 3;
    }
    if (pct < 0 && have_mv) pct = voltage_percent(mv);
    if (have_mv) last_mv = mv;
    /* Time estimate. The fuel gauge works out "time to empty" from its own average
     * current; it is smoothed here so it does not jump between a game and a menu. */
    {
        static int smooth = -1, readings; static bool was_usb;
        if (*usb != was_usb) { smooth = -1; readings = 0; was_usb = *usb; }
        uint16_t tte = 0xffff, ttf = 0xffff, avg = 0;
        const bool have_avg = read_word(REG_AVG_CURRENT, &avg);
        if (have_avg) avg_ma = (int16_t)avg;
        int candidate = -1;
        if (!*usb) {
            if (read_word(REG_TIME_TO_EMPTY, &tte) && tte != 0xffff && tte > 0 && tte < 100 * 60) candidate = tte;
            else if (have_avg && (int16_t)avg < -5 && remaining && remaining < 5000)
                candidate = (int)remaining * 60 / -(int16_t)avg;
        } else if (*charging) {
            if (read_word(REG_TIME_TO_FULL, &ttf) && ttf != 0xffff && ttf > 0 && ttf < 24 * 60) candidate = ttf;
        }
        /* The gauge sometimes skips a reading (e.g. near full). Keep the last value
         * through up to 3 misses so the screen does not flicker it on and off. */
        static int misses;
        if (candidate < 0) {
            if (++misses >= 4 || (*usb && !*charging)) { smooth = -1; readings = 0; est_minutes = -1; }
        } else {
            misses = 0;
            smooth = smooth < 0 ? candidate : (smooth * 3 + candidate) / 4;
            ++readings;
            /* Wait 40 s for a steady value; show whole 5-minute steps above an hour so the
             * status line is not redrawn every 20 s for a one-minute change. */
            int shown = smooth > 60 ? (smooth + 2) / 5 * 5 : smooth;
            if (readings >= 2 && (est_minutes < 0 || abs(shown - est_minutes) >= (shown > 60 ? 5 : 2))) {
                est_minutes = shown;
                ESP_LOGI(TAG, "BATTERY_TIME,minutes,%d,to_full,%d,gauge,%d,avg_ma,%d", shown, *usb, candidate, avg_ma);
            }
        }
        est_to_full = *usb;
        /* Recent readings, kept for "rc battlog" (the log is silent while unplugged). */
        hist[hist_n % HIST].t = (uint32_t)(esp_timer_get_time() / 1000000);
        hist[hist_n % HIST].pct = (int8_t)(pct < 0 ? -1 : pct);
        hist[hist_n % HIST].pin = pin_usb; hist[hist_n % HIST].usb = *usb; hist[hist_n % HIST].chg = *charging;
        hist[hist_n % HIST].ma = have_current ? (int16_t)raw_current : 0;
        hist[hist_n % HIST].est = (int16_t)est_minutes;
        ++hist_n;
    }
    if (*usb && have_mv) {
        if (!*charging && mv >= 4150) pct = 100;
        else if (*charging && mv >= 4140 && pct < 95) pct = 95;
    }
    *percent = pct;
}

static void battery_task(void *arg)
{
    (void)arg;
    int last = -2; bool prev_usb = false, last_chg = false;
    unsigned low_reads = 0, polls = 0;
    int last_temp = -2000;
    for (;;) {
        int pct; bool usb, chg;
        read_battery(&pct, &usb, &chg);
        last_pct = pct; last_usb = usb;
        /* Two low readings in a row (40 s) before we call it critical: one bad read must not
         * switch the Sticky off. USB power clears it. */
        low_reads = (pct >= 0 && pct <= 5 && !usb) ? low_reads + 1 : 0;
        critical = low_reads >= 2;
        if (polls++ % 3 == 0) {   /* temperature once a minute */
            read_temperature();
            if (temp_c10 > -1000 && (temp_c10 - last_temp > 10 || last_temp - temp_c10 > 10)) {
                ESP_LOGI(TAG, "TEMPERATURE,c10,%d", temp_c10);
                last_temp = temp_c10;
            }
        }
        ssd1681_set_battery(pct, usb, chg);
        ssd1681_set_battery_time(est_minutes, est_to_full);
        if (pct != last || usb != prev_usb || chg != last_chg)
            ESP_LOGI(TAG, "BATTERY,percent,%d,usb,%d,charging,%d,critical,%d", pct, usb, chg, critical);
        last = pct; prev_usb = usb; last_chg = chg;
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t battery_start(void)
{
    const gpio_config_t pins = {
        .pin_bit_mask = (1ULL << PIN_EXTERNAL_POWER) | (1ULL << PIN_CHARGE_STATE),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&pins);
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_1, .sda_io_num = PIN_SENSOR_SDA, .scl_io_num = PIN_SENSOR_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &bus);
    if (err == ESP_OK) {
        const i2c_device_config_t dev = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = GAUGE_ADDR, .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(bus, &dev, &gauge) != ESP_OK) gauge = NULL;
        const i2c_device_config_t rtc = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = CLOCK_ADDR, .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(bus, &rtc, &clock_chip) != ESP_OK) clock_chip = NULL;
        const i2c_device_config_t sht = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x44, .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(bus, &sht, &thermo) != ESP_OK) thermo = NULL;
        clock_chip_load();
    } else ESP_LOGW(TAG, "sensor I2C bus: %s (percent from voltage unavailable)", esp_err_to_name(err));
    return xTaskCreate(battery_task, "battery", 3072, NULL, 1, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
