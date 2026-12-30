#include "power.h"
#include "game_audio.h"
#include "game_session.h"
#include "game_storage.h"
#include "menu.h"
#include "screen.h"
#include "screen_draw.h"
#include "battery.h"
#include "settings_ui.h"
#include "sound.h"
#include "ssd1681_fast.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "player";

void power_off(void)
{
    if (!game_session_ensure_saved()) return;
    esp_err_t error = esp_sleep_enable_ext0_wakeup(GPIO_NUM_4, 0);
    if (!error) error = rtc_gpio_pullup_en(GPIO_NUM_4);
    if (!error) error = rtc_gpio_pulldown_dis(GPIO_NUM_4);
    if (!error) error = game_storage_close();
    if (error) { menu_notice("POWER ERROR", "COULD NOT PREPARE SLEEP", "TRY AGAIN"); return; }
    const bool low = battery_critical();
    sound_play(low ? SOUND_WARN : SOUND_OFF);
    if (settings_extra(EXTRA_SLEEP_SCREEN)) {
        /* Sleep screen: e-ink keeps it with no power. Last game frame (if any) at 2x,
         * the game name, how to wake, and the battery. */
        static uint8_t *pic;
        if (!pic) pic = heap_caps_malloc(320 / 8 * 288, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        const bool have = pic && game_session_sleep_picture(pic);
        char batt[24];
        const int pct = battery_percent();
        if (pct >= 0) snprintf(batt, sizeof batt, "BATTERY %d%%", pct); else batt[0] = 0;
        screen_draw_sleep(screen_panel(), have, game_session_ready() ? game_session_name() : "",
                          low ? "BATTERY LOW - PLEASE CHARGE" : "SLEEPING - PRESS OK TO WAKE", batt);
        if (have) ssd1681_set_overlay(pic, 320, 288, 40, 12);
        const bool shown = screen_show_full("SLEEP");
        ssd1681_set_overlay(NULL, 0, 0, 0, 0);
        if (!shown) return;
    } else if (!screen_message("OFF", low ? "BATTERY LOW - PLEASE CHARGE" : "GAME PROGRESS SAVED",
                               "PRESS OK TO TURN ON", "STORED IN STICKY FLASH")) return;
    if (!screen_close()) return;

    const gpio_config_t rails = {
        .pin_bit_mask = (1ULL << GPIO_NUM_38) | (1ULL << GPIO_NUM_39) |
                        (1ULL << GPIO_NUM_41) | (1ULL << GPIO_NUM_42) |
                        (1ULL << GPIO_NUM_45) | (1ULL << GPIO_NUM_46) |
                        (1ULL << GPIO_NUM_47),
        .mode = GPIO_MODE_OUTPUT,
    };
    error = gpio_config(&rails);
    if (error) {
        menu_notice("POWER ERROR", "COULD NOT CONFIGURE POWER RAILS", "TRY AGAIN");
        return;
    }
    gpio_set_level(GPIO_NUM_38, 0); /* Microphone rail off. */
    gpio_set_level(GPIO_NUM_39, 0); /* Active-low charger enable. */
    gpio_set_level(GPIO_NUM_41, 0); /* Touch reset asserted. */
    gpio_set_level(GPIO_NUM_42, 0); /* Touch rail off. */
    gpio_set_level(GPIO_NUM_45, 1); /* Battery hold. */
    gpio_set_level(GPIO_NUM_46, 1); /* Battery lock. */
    gpio_set_level(GPIO_NUM_47, 0);
    const gpio_num_t held[] = {
        GPIO_NUM_38, GPIO_NUM_39, GPIO_NUM_41, GPIO_NUM_42,
        GPIO_NUM_45, GPIO_NUM_46, GPIO_NUM_47,
    };
    for (unsigned i = 0; !error && i < sizeof(held) / sizeof(held[0]); ++i)
        error = gpio_hold_en(held[i]);
    if (error) {
        for (unsigned i = 0; i < sizeof(held) / sizeof(held[0]); ++i)
            gpio_hold_dis(held[i]);
        menu_notice("POWER ERROR", "COULD NOT HOLD POWER STATE", "TRY AGAIN"); return;
    }
    gpio_deep_sleep_hold_en();
    while (gpio_get_level(GPIO_NUM_4) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    game_audio_shutdown();
    ESP_LOGI(TAG, "PLAYER_OFF,saved,1,wake,BOOT");
    esp_deep_sleep_start();
}

/* Re-drive every retained power rail before releasing deep-sleep holds. */
esp_err_t power_enable_battery(void)
{
    const gpio_config_t rails = {
        .pin_bit_mask = (1ULL << GPIO_NUM_38) | (1ULL << GPIO_NUM_39) |
                        (1ULL << GPIO_NUM_41) | (1ULL << GPIO_NUM_42) |
                        (1ULL << GPIO_NUM_45) | (1ULL << GPIO_NUM_46) |
                        (1ULL << GPIO_NUM_47),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_set_level(GPIO_NUM_38, 0);
    gpio_set_level(GPIO_NUM_39, 0);
    gpio_set_level(GPIO_NUM_41, 1);
    gpio_set_level(GPIO_NUM_42, 1);
    gpio_set_level(GPIO_NUM_45, 1);
    gpio_set_level(GPIO_NUM_46, 1);
    gpio_set_level(GPIO_NUM_47, 0);
    esp_err_t error = gpio_config(&rails);
    gpio_deep_sleep_hold_dis();
    const gpio_num_t held[] = {
        GPIO_NUM_38, GPIO_NUM_39, GPIO_NUM_41, GPIO_NUM_42,
        GPIO_NUM_45, GPIO_NUM_46, GPIO_NUM_47,
    };
    for (unsigned i = 0; !error && i < sizeof(held) / sizeof(held[0]); ++i)
        error = gpio_hold_dis(held[i]);
    if (!error) {
        gpio_set_level(GPIO_NUM_38, 0);
        gpio_set_level(GPIO_NUM_39, 0);
        gpio_set_level(GPIO_NUM_41, 1);
        gpio_set_level(GPIO_NUM_42, 1);
        gpio_set_level(GPIO_NUM_45, 1);
        gpio_set_level(GPIO_NUM_46, 0);
        esp_rom_delay_us(10);
        gpio_set_level(GPIO_NUM_46, 1);
        gpio_set_level(GPIO_NUM_47, 0);
        ESP_LOGI(TAG, "PLAYER_BATTERY_LATCH,hold,45,lock,46");
    }
    return error;
}
