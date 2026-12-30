#include <string.h>
#include "epaper_panel_priv.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_debug_log.h"

static const char *TAG = "ssd1677";

/* Sticky Boy copy of ssd1677.c with a speed experiment ("rc epd <level> [temp]").
 * All levels use the panel's own built-in (OTP) waveforms; no custom LUTs.
 *   0 = stock: power up, read sensor, load LUT, update, power down (0xFF)
 *   1 = stay powered between updates (0xFC)
 *   2 = 1 + reuse the loaded LUT instead of reloading it (0xCC)
 *   3 = 2 + pretend a warmer panel (0x1A) so the built-in LUT is shorter */
static esp_err_t write_reg8(seeed_epaper_panel_t *panel, uint8_t command, uint8_t value);
static int fast_level = 2;   /* measured: 614 ms -> 470 ms busy, same built-in waveform */
static int forced_temp = 0x5A;
static bool lut_loaded;
static bool custom_ready;       /* level 4: custom LUT is in the register */
static bool otp_ready;          /* the panel's own voltages are loaded (after a stock update) */
static bool lut_reinstall;      /* level 4: write the custom LUT before the next update */
static unsigned custom_count;

/* Overlapped refresh (Sticky Boy): in play, a quick (level 4) partial refresh is started
 * and left running, so the next picture can be built while the panel is busy. Every
 * later command first waits for that refresh to finish (settle), so nothing is ever
 * written to the panel while it is updating. */
static uint64_t driver_log_ms(void);
static bool async_refresh;
static bool refresh_in_flight;
static uint64_t in_flight_since;
static uint32_t wait_sum_ms, wait_n;
void seeed_epaper_ssd1677_async_refresh(bool on) { async_refresh = on; }
static esp_err_t settle(seeed_epaper_panel_t *panel)
{
    if (!refresh_in_flight) return ESP_OK;
    const uint64_t t0 = driver_log_ms();
    if (t0 - in_flight_since < 3) vTaskDelay(pdMS_TO_TICKS(3));   /* BUSY must have gone high first */
    esp_err_t err = seeed_epaper_panel_wait_ready(panel);
    refresh_in_flight = false;
    wait_sum_ms += (uint32_t)(driver_log_ms() - t0); 
    if (++wait_n == 50) {
        ESP_LOGI(TAG, "EPD_OVERLAP,refresh_ms,%llu,waited_ms,%u", (unsigned long long)(driver_log_ms() - in_flight_since), (unsigned)(wait_sum_ms / wait_n));
        wait_sum_ms = 0; wait_n = 0;
    }
    return err;
}
esp_err_t seeed_epaper_ssd1677_settle(seeed_epaper_panel_t *panel) { return settle(panel); }

/* Power the panel's high-voltage section down while the picture is still. */
esp_err_t seeed_epaper_ssd1677_sticky_idle(seeed_epaper_panel_t *panel)
{
    ESP_RETURN_ON_ERROR(settle(panel), "ssd1677", "settle");
    if (fast_level == 0 || !lut_loaded) return ESP_OK;
    lut_loaded = false;          /* the custom LUT stays in its register through power-off */
    ESP_RETURN_ON_ERROR(write_reg8(panel, 0x22, 0x03), "ssd1677", "write reg failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x20), "ssd1677", "write command failed");
    return seeed_epaper_panel_wait_ready(panel);
}

/* Level 4: custom black/white waveform (volatile command 0x32 only; never 0x30/OTP).
 * Voltages, VCOM and gate settings stay as the panel's own OTP loaded them:
 * the first update after power-up runs stock (0xFC, which loads OTP LUT+voltages),
 * then only the 105-byte timing table is replaced.
 * Layout (SSD1677): 5 x 10 VS bytes (LUT0..LUT3, VCOM; 4 phases x 2 bits, 01=VSH1/black,
 * 10=VSL/white), 10 groups x 5 bytes (TPA..TPD, repeat), 5 frame-rate bytes.
 * Pixel index = old(0x26)<<1 | new(0x24), 1 = white. */
static int lut_frames = 2;      /* frames per phase (4 phases). 1 looked faded in play; 2 = 40 ms, good contrast */
static int lut_touch = 0;       /* optional touch-up frames for unchanged pixels */
static int lut_fr = 0x8F;       /* frame-rate byte, as used by FreeInk/Papyrix on SSD1677 */
static int clean_every = 0;     /* every N custom updates, run one stock update (0 = off) */

/* Wiggle: before the main push, shake each changing pixel back and forth
 * (lut_wiggle pairs, lut_wiggle_fr frames each half) to loosen the old picture,
 * the way the factory waveform does, but short. 0 = off (plain push).
 * lut_wiggle_away: 0 = first half toward the new colour, 1 = away from it first. */
static int lut_wiggle = 1, lut_wiggle_fr = 1, lut_wiggle_away = 1;   /* on: 1 pair, away-first (chosen on glass) */

static void build_custom_lut(uint8_t lut[105])
{
    /* VS: 2 bits per phase A..D, 01 = VSH1 (to black), 10 = VSL (to white).
     * LUT1 = black -> white, LUT2 = white -> black. */
    memset(lut, 0, 105);
    uint8_t *tp = lut + 50;
    unsigned g = 0;
    if (lut_wiggle > 0) {
        const uint8_t to_white_first = lut_wiggle_away ? 0x60 : 0x90;  /* A,B = (VSL,VSH1) or (VSH1,VSL) */
        const uint8_t to_black_first = lut_wiggle_away ? 0x90 : 0x60;
        lut[10 * 1 + g] = to_white_first;
        lut[10 * 2 + g] = to_black_first;
        tp[g * 5 + 0] = tp[g * 5 + 1] = (uint8_t)lut_wiggle_fr;
        tp[g * 5 + 4] = (uint8_t)(lut_wiggle - 1);       /* repeat count: 0 = once */
        ++g;
    }
    lut[10 * 1 + g] = 0xAA;                          /* LUT1: black -> white, VSL x4 phases */
    lut[10 * 2 + g] = 0x55;                          /* LUT2: white -> black, VSH1 x4 phases */
    if (lut_touch) { lut[10 * 0 + g + 1] = 0x40; lut[10 * 3 + g + 1] = 0x80; }  /* keep b/b dark, w/w light */
    tp[g * 5 + 0] = tp[g * 5 + 1] = tp[g * 5 + 2] = tp[g * 5 + 3] = (uint8_t)lut_frames;
    if (lut_touch) tp[(g + 1) * 5] = (uint8_t)lut_touch;
    memset(lut + 100, lut_fr, 5);
}

void seeed_epaper_ssd1677_set_wiggle(int pairs, int frames, int away)
{
    if (pairs >= 0 && pairs <= 4) lut_wiggle = pairs;
    if (frames >= 1 && frames <= 4) lut_wiggle_fr = frames;
    if (away == 0 || away == 1) lut_wiggle_away = away;
    custom_ready = false;
    ESP_LOGI(TAG, "EPD_WIGGLE,pairs,%d,frames,%d,away,%d", lut_wiggle, lut_wiggle_fr, lut_wiggle_away);
}

/* Sharpen when still (Papercade): one longer push with no wiggle, then back to the play
 * waveform. Only the 105-byte timing table is rewritten (volatile 0x32, as always); the
 * panel's own voltages stay loaded, so no stock update is forced. Returns false when the
 * custom waveform is not active, so the caller skips the push. */
static int saved_frames = -1, saved_wiggle;
bool seeed_epaper_ssd1677_deep_push(int frames)
{
    if (fast_level != 4 || !otp_ready || !custom_ready || frames < 1 || frames > 12) return false;
    if (saved_frames < 0) { saved_frames = lut_frames; saved_wiggle = lut_wiggle; }
    lut_frames = frames; lut_wiggle = 0;
    lut_reinstall = true;
    return true;
}
void seeed_epaper_ssd1677_deep_push_done(void)
{
    if (saved_frames < 0) return;
    lut_frames = saved_frames; lut_wiggle = saved_wiggle; saved_frames = -1;
    lut_reinstall = true;   /* the next update rewrites the normal table first */
}

void seeed_epaper_ssd1677_set_custom(int frames, int touch, int fr, int clean)
{
    if (frames >= 1 && frames <= 40) lut_frames = frames;
    if (touch >= 0 && touch <= 10) lut_touch = touch;
    if (fr > 0 && fr < 256) lut_fr = fr;
    if (clean >= 0) clean_every = clean;
    custom_ready = false;
    ESP_LOGI(TAG, "EPD_CUSTOM,frames,%d,touch,%d,fr,0x%02x,clean,%d", lut_frames, lut_touch, lut_fr, clean_every);
}

/* Menus (Sticky Boy): switch between the quick custom waveform and the panel's own one
 * without the extra stock update set_fast() costs. Going back to the quick one just
 * rewrites the 105-byte LUT before the next update (voltages are already loaded). */
void seeed_epaper_ssd1677_menu_wave(bool quick)
{
    if (quick) {
        if (fast_level != 4) { fast_level = 4; custom_ready = false; lut_reinstall = otp_ready; }
    } else if (fast_level != 2) {
        fast_level = 2; lut_loaded = false;   /* next update reloads the built-in LUT (0xFC) */
        custom_ready = false;
    }
}

void seeed_epaper_ssd1677_set_fast(int level, int temp)
{
    fast_level = level < 0 ? 0 : level > 4 ? 4 : level;
    custom_ready = false;
    if (temp > 0 && temp < 0x7F) forced_temp = temp;
    lut_loaded = false;
    ESP_LOGI(TAG, "EPD_FAST,level,%d,temp,%d", fast_level, forced_temp);
}

static uint64_t driver_log_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static const char *driver_mode_name(seeed_epaper_refresh_mode_t mode)
{
    switch (mode) {
    case SEEED_EPAPER_REFRESH_PARTIAL:
        return "partial";
    case SEEED_EPAPER_REFRESH_GRAY4:
        return "gray4";
    case SEEED_EPAPER_REFRESH_FULL:
    default:
        return "full";
    }
}

static esp_err_t write_reg8(seeed_epaper_panel_t *panel, uint8_t command, uint8_t value)
{
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, command), "ssd1677", "write command failed");
    return seeed_epaper_panel_write_data(panel, &value, 1);
}

static esp_err_t ssd1677_init_base(seeed_epaper_panel_t *panel, seeed_epaper_refresh_mode_t mode)
{
    const uint64_t start_ms = driver_log_ms();
    APP_EPAPER_DEBUG_LOGI(TAG,
             "init_base start: mode=%s size=%ux%u",
             driver_mode_name(mode),
             (unsigned)panel->info.width,
             (unsigned)panel->info.height);
    otp_ready = false; lut_reinstall = false;   /* registers start over */
    const uint8_t softstart[] = {0xAE, 0xC7, 0xC3, 0xC0, 0x80};
    const uint8_t driver_output[] = {
        (uint8_t)((panel->info.height - 1U) & 0xFF),
        (uint8_t)((panel->info.height - 1U) >> 8),
        0x02,
    };
    const uint8_t ram_x[] = {
        0x00,
        0x00,
        (uint8_t)((panel->info.width - 1U) & 0xFF),
        (uint8_t)((panel->info.width - 1U) >> 8),
    };
    const uint8_t ram_y[] = {
        0x00,
        0x00,
        (uint8_t)((panel->info.height - 1U) & 0xFF),
        (uint8_t)((panel->info.height - 1U) >> 8),
    };
    const uint8_t zero2[] = {0x00, 0x00};
    uint8_t border_waveform;
    if (mode == SEEED_EPAPER_REFRESH_GRAY4) {
        border_waveform = 0x00;                         //4_gray_surpport
    } else if (mode == SEEED_EPAPER_REFRESH_PARTIAL) {
        border_waveform = 0x80;
    } else {
        border_waveform = 0x01;
    }

    lut_loaded = false;
    custom_ready = false;
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_reset(panel), "ssd1677", "reset failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_wait_ready(panel), "ssd1677", "wait ready failed");
    if (mode == SEEED_EPAPER_REFRESH_FULL) {
        ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x12), "ssd1677", "write command failed");
        ESP_RETURN_ON_ERROR(seeed_epaper_panel_wait_ready(panel), "ssd1677", "wait ready failed");
    }
    ESP_RETURN_ON_ERROR(write_reg8(panel, 0x18, 0x80), "ssd1677", "write reg failed");
    ESP_RETURN_ON_ERROR(write_reg8(panel, 0x3C, border_waveform), "ssd1677", "write reg failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x0C), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, softstart, sizeof(softstart)), "ssd1677", "write softstart failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x01), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, driver_output, sizeof(driver_output)), "ssd1677", "write driver output failed");
    ESP_RETURN_ON_ERROR(write_reg8(panel, 0x11, 0x03), "ssd1677", "write reg failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x44), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, ram_x, sizeof(ram_x)), "ssd1677", "write ram x failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x45), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, ram_y, sizeof(ram_y)), "ssd1677", "write ram y failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x4E), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, zero2, sizeof(zero2)), "ssd1677", "write counter x failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x4F), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, zero2, sizeof(zero2)), "ssd1677", "write counter y failed");
    esp_err_t err = seeed_epaper_panel_wait_ready(panel);
    APP_EPAPER_DEBUG_LOGI(TAG,
             "init_base done: mode=%s elapsed=%llums err=%s",
             driver_mode_name(mode),
             (unsigned long long)(driver_log_ms() - start_ms),
             esp_err_to_name(err));
    return err;
}

static esp_err_t ssd1677_init_mode(seeed_epaper_panel_t *panel, seeed_epaper_refresh_mode_t mode)
{
    ESP_RETURN_ON_ERROR(settle(panel), "ssd1677", "settle");
    APP_EPAPER_DEBUG_LOGI(TAG, "init_mode: %s", driver_mode_name(mode));
    ESP_RETURN_ON_ERROR(ssd1677_init_base(panel, mode), "ssd1677", "base init failed");
    return ESP_OK;
}

static esp_err_t ssd1677_set_window(seeed_epaper_panel_t *panel, const seeed_epaper_area_t *area)
{
    ESP_RETURN_ON_ERROR(settle(panel), "ssd1677", "settle");
    APP_EPAPER_DEBUG_LOGI(TAG,
             "set_window: x=%u y=%u w=%u h=%u",
             (unsigned)area->x,
             (unsigned)area->y,
             (unsigned)area->width,
             (unsigned)area->height);
    const uint16_t x_end = (uint16_t)(area->x + area->width - 1U);
    const uint16_t y_end = (uint16_t)(area->y + area->height - 1U);
    const uint8_t ram_x[] = {
        (uint8_t)(area->x & 0xFF),
        (uint8_t)(area->x >> 8),
        (uint8_t)(x_end & 0xFF),
        (uint8_t)(x_end >> 8),
    };
    const uint8_t ram_y[] = {
        (uint8_t)(area->y & 0xFF),
        (uint8_t)(area->y >> 8),
        (uint8_t)(y_end & 0xFF),
        (uint8_t)(y_end >> 8),
    };
    const uint8_t cursor_x[] = {
        (uint8_t)(area->x & 0xFF),
        (uint8_t)(area->x >> 8),
    };
    const uint8_t cursor_y[] = {
        (uint8_t)(area->y & 0xFF),
        (uint8_t)(area->y >> 8),
    };

    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x44), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, ram_x, sizeof(ram_x)), "ssd1677", "write ram x failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x45), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, ram_y, sizeof(ram_y)), "ssd1677", "write ram y failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x4E), "ssd1677", "write command failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, cursor_x, sizeof(cursor_x)), "ssd1677", "write cursor x failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x4F), "ssd1677", "write command failed");
    return seeed_epaper_panel_write_data(panel, cursor_y, sizeof(cursor_y));
}

static esp_err_t ssd1677_write_image(seeed_epaper_panel_t *panel, const uint8_t *buffer, size_t len, bool previous_plane)
{
    APP_EPAPER_DEBUG_LOGI(TAG,
             "write_image: plane=%s len=%u",
             previous_plane ? "previous" : "current",
             (unsigned)len);
    ESP_RETURN_ON_ERROR(settle(panel), "ssd1677", "settle");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, previous_plane ? 0x26 : 0x24), "ssd1677", "write command failed");
    return seeed_epaper_panel_write_data(panel, buffer, len);
}

static esp_err_t ssd1677_refresh(seeed_epaper_panel_t *panel, seeed_epaper_refresh_mode_t mode)
{
    ESP_RETURN_ON_ERROR(settle(panel), "ssd1677", "settle");
    const uint64_t start_ms = driver_log_ms();
    APP_EPAPER_DEBUG_LOGI(TAG, "refresh start: mode=%s", driver_mode_name(mode));

    //4_gray_surpport: forced temperature before gray4 refresh, ref: Force_temprature_EPD_by_OTP_Update
    if (mode == SEEED_EPAPER_REFRESH_GRAY4) {
        const uint8_t temp_comp[] = {0x67, 0x00};
        ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x1A),
                            "ssd1677", "write temp command failed");
        ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, temp_comp, sizeof(temp_comp)),
                            "ssd1677", "write temp data failed");
    }

    uint8_t value;
    if (mode == SEEED_EPAPER_REFRESH_GRAY4) {
        value = 0xD7;
    } else if (mode == SEEED_EPAPER_REFRESH_PARTIAL) {
        if (fast_level == 4 && lut_reinstall && otp_ready) {
            uint8_t lut[105];
            build_custom_lut(lut);
            ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x32), "ssd1677", "lut failed");
            ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, lut, sizeof lut), "ssd1677", "lut failed");
            custom_ready = true;
            lut_reinstall = false;
        }
        if (fast_level == 4) {
            if (clean_every && custom_ready && ++custom_count >= (unsigned)clean_every) {
                custom_count = 0; custom_ready = false; lut_loaded = false;   /* one stock pass */
            }
            if (!custom_ready) {
                value = 0xFC;            /* stock update; also loads OTP LUT + voltages */
            } else value = lut_loaded ? 0x0C : 0xCC;  /* already powered: just run the LUT */
        } else if (fast_level == 0) value = 0xFF;
        else if (fast_level == 1 || (fast_level == 2 && !lut_loaded)) value = 0xFC;
        else if (fast_level == 3 && !lut_loaded) {
            const uint8_t temp[] = {(uint8_t)forced_temp, 0x00};
            ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x1A), "ssd1677", "temp failed");
            ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_data(panel, temp, sizeof temp), "ssd1677", "temp failed");
            value = 0xDC;                     /* clock+analog on, load LUT (no sensor), mode 2 */
        } else value = 0xCC;                  /* clock+analog on, mode 2 with loaded LUT */
        lut_loaded = fast_level >= 2;
    } else {
        value = 0xF7;
        lut_loaded = false;                   /* full refresh loads mode 1 and powers down */
        custom_ready = false;                 /* ...and replaces the LUT register */
    }
    ESP_RETURN_ON_ERROR(write_reg8(panel, 0x22, value), "ssd1677", "write reg failed");
    ESP_RETURN_ON_ERROR(seeed_epaper_panel_write_command(panel, 0x20), "ssd1677", "write command failed");
    if (async_refresh && mode == SEEED_EPAPER_REFRESH_PARTIAL && value == 0x0C) {
        /* Quick game update: let it run; the next panel command waits for it. */
        refresh_in_flight = true; in_flight_since = driver_log_ms();
        return ESP_OK;
    }
    esp_err_t err = seeed_epaper_panel_wait_ready(panel);
    if (err == ESP_OK && (value == 0xFC || value == 0xFF || value == 0xF7)) otp_ready = true;
    if (err == ESP_OK && mode == SEEED_EPAPER_REFRESH_PARTIAL && fast_level == 4 && value == 0xFC) {
        uint8_t lut[105];
        build_custom_lut(lut);
        err = seeed_epaper_panel_write_command(panel, 0x32);
        if (err == ESP_OK) err = seeed_epaper_panel_write_data(panel, lut, sizeof lut);
        custom_ready = err == ESP_OK;
    }
    if (mode == SEEED_EPAPER_REFRESH_PARTIAL)
        ESP_LOGI(TAG, "EPD_PARTIAL,level,%d,cmd,0x%02x,busy_ms,%llu", fast_level, value,
                 (unsigned long long)(driver_log_ms() - start_ms));
    APP_EPAPER_DEBUG_LOGI(TAG,
             "refresh done: mode=%s elapsed=%llums err=%s",
             driver_mode_name(mode),
             (unsigned long long)(driver_log_ms() - start_ms),
             esp_err_to_name(err));
    return err;
}

static esp_err_t ssd1677_sleep(seeed_epaper_panel_t *panel)
{
    ESP_RETURN_ON_ERROR(settle(panel), "ssd1677", "settle");
    const uint64_t start_ms = driver_log_ms();
    APP_EPAPER_DEBUG_LOGI(TAG, "sleep start");
    otp_ready = false; lut_reinstall = false; custom_ready = false;   /* deep sleep loses the registers */
    ESP_RETURN_ON_ERROR(write_reg8(panel, 0x10, 0x03), "ssd1677", "write reg failed");
    vTaskDelay(pdMS_TO_TICKS(100));
    APP_EPAPER_DEBUG_LOGI(TAG,
             "sleep done: elapsed=%llums",
             (unsigned long long)(driver_log_ms() - start_ms));
    return ESP_OK;
}

/* Swapped in by ssd1677_compat.c in place of the stock driver. */
const seeed_epaper_driver_t *seeed_epaper_ssd1677_sticky_driver(void)
{
    static const seeed_epaper_driver_t driver = {
        .name = "SSD1677-sticky",
        .info = {
            .width = 800,
            .height = 480,
            .native_bpp = 1,
            .supports_partial = true,
            .supports_gray4 = true,       //4_gray_surpport
            .supports_color = false,
        },
        .init_mode = ssd1677_init_mode,
        .set_window = ssd1677_set_window,
        .write_image = ssd1677_write_image,
        .refresh = ssd1677_refresh,
        .sleep = ssd1677_sleep,
    };
    return &driver;
}
