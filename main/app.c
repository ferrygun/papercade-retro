#include "controller.h"
#include "esp_heap_caps.h"
#include "display_config.h"
#include "display_preset.h"
#include "game_audio.h"
#include "game_session.h"
#include "gray_settings_ui.h"
#include "input.h"
#include "fast_display.h"
#include "menu.h"
#include "power.h"
#include "screen.h"
#include "settings_ui.h"
#include "upload_mode.h"
#include "remote.h"
#include "battery.h"
#include "sound.h"
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "player";

static void run_player(void)
{
    esp_err_t error = power_enable_battery();
    rtc_gpio_deinit(GPIO_NUM_4);
    const gpio_config_t boot = {.pin_bit_mask = 1ULL << GPIO_NUM_4,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    if (!error) error = gpio_config(&boot);
    /* Consume the wake press so it cannot select an item on the startup menu. */
    while (!error && gpio_get_level(GPIO_NUM_4) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    if (error == ESP_OK) error = input_start_hardware_watch();
    nvs_handle_t settings;
    if (error == ESP_OK) error = nvs_flash_init(); /* Never erase user NVS on an init error. */
    if (error == ESP_OK) error = nvs_open("gamepad", NVS_READWRITE, &settings);
    if (error != ESP_OK) { screen_message("STARTUP ERROR", "RESET TO RETRY", "CHECK USB LOG", ""); return; }
    input_load_mapping(settings);
    controller_load(settings);
    settings_ui_init(settings);
    (void)display_preset_load_active();
    settings_ui_load_display();
    gray_settings_ui_load();
    settings_ui_load_toggles();
    const bool sound_enabled = settings_ui_sound_enabled();
    esp_err_t audio_error = game_audio_init(32000);
    game_audio_set_enabled(sound_enabled);
    ESP_LOGI(TAG, "PLAYER_SOUND,enabled,%u", sound_enabled);
    if (audio_error) ESP_LOGW(TAG, "AUDIO_UNAVAILABLE,error,%d", audio_error);
    /* Transport and emulator task need internal RAM; the first screen gives the grayscale planner
     * whatever is left, so it comes after them. */
    error = controller_start();
    if (error) ESP_LOGE(TAG, "PLAYER_CONTROLLER_START_FAILED,error,%s", esp_err_to_name(error));
    game_session_mem_mark("after_controller");
    if (error || !game_session_start()) {
        screen_message("STARTUP ERROR", "CANNOT START PLAYER", "CHECK USB LOG", "RESET TO RETRY"); return;
    }
    game_session_mem_mark("after_session_start");
    if (!screen_message("STICKY BOY", "TOUCH CONTROLS BELOW", "HOLD OK TO EXIT GAME", "")) return;
    input_wait_release();
    game_session_mem_mark("after_first_screen");
    {   /* The new firmware started and drew its screens: keep it. */
        esp_ota_img_states_t st;
        const esp_partition_t *run = esp_ota_get_running_partition();
        if (esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "OTA_CONFIRMED,slot,%s", run->label);
        } else ESP_LOGI(TAG, "OTA_RUNNING,slot,%s", run ? run->label : "?");
    }
    sound_play(SOUND_ON);
    /* Woken from sleep by the button: optionally go straight back into the last game. */
    bool wake_resume = settings_extra(EXTRA_WAKE_INTO_GAME) &&
                       esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0;
    unsigned selected = 0;
    while (!screen_failed()) {
        if (settings_extra(EXTRA_LOW_BATTERY_OFF) && battery_critical()) { power_off(); continue; }
        const char *items[] = {"RESUME GAME", "GAMES", "ADD GAMES", "SETTINGS", "POWER OFF"};
        const char *no_game[] = {"GAMES","ADD GAMES","SETTINGS","POWER OFF"};
        int choice;
        bool resumed = false;
        if (wake_resume) {
            wake_resume = false;
            resumed = game_session_resume_last();
            choice = resumed ? 0 : -9;   /* -9: show HOME as usual */
        } else choice = -9;
        if (choice == -9) {
            const bool ready_now = game_session_ready();
            menu_set_idle_timeout(5LL * 60 * 1000000);   /* auto-sleep on HOME after 5 minutes */
            choice = menu_choose("HOME", ready_now ? game_session_name() : "CHOOSE A GAME TO START",
                                 ready_now ? items : no_game, ready_now ? 5 : 4, &selected, NULL);
            menu_set_idle_timeout(0);
        }
        if (choice == -2) break;
        if (choice == MENU_IDLE) { power_off(); continue; }
        if(choice>=0 && !resumed && !game_session_ready()) {const unsigned indices[]={1,2,3,4};choice=indices[choice];}
        bool play = false;
        if (choice == 0) play = resumed || game_session_ensure_saved();
        else if (choice == 1) play = game_session_select();
        else if (choice == 2) play = upload_mode_run() && game_session_select(); /* new game: go straight to the list */
        else if (choice == 3) settings_ui_open();
        else if (choice == 4) power_off();
        if (play && !screen_failed() && input_wait_controller()) {
            if (!screen_close()) break;
            input_wait_release(); input_clear_events();
            for (;;) {
                const unsigned ended = game_session_play();
                if (screen_failed()) break;
                /* Pausing no longer waits for the checkpoint (a SNES one takes ~6 s to write):
                 * it is saved when the game is left, before sleep, or with SAVE CHECKPOINT. */
                if (ended == GAME_SESSION_IDLE) { game_session_ensure_saved(); power_off(); break; }   /* saves, then sleeps */
                /* Pause menu (MENU button or holding OK). */
                const char *pause_items[] = {"RESUME", "SAVE CHECKPOINT", "SCREENSHOT", "SETTINGS", "QUIT TO HOME"};
                unsigned pause_sel = 0; int action;
                do {
                    action = menu_choose("PAUSED", game_session_name(), pause_items, 5, &pause_sel, NULL);
                    if (action == 1) game_session_save_state();
                    else if (action == 2) {
                        bool card = false; char name[64];
                        if (game_session_screenshot(&card, name, sizeof name)) {
                            sound_play(SOUND_SHUTTER);
                            menu_notice("SCREENSHOT SAVED", card ? "ON THE MEMORY CARD" : "ON THE STICKY", name);
                        } else menu_notice("SCREENSHOT FAILED", "COULD NOT SAVE THE PICTURE", "");
                    }
                    else if (action == 3) settings_ui_open();
                } while (action >= 1 && action <= 3);
                if (action == -1) action = 0;   /* BACK on the pause menu resumes the game */
                if (action != 0) game_session_ensure_saved();   /* leaving the game (or sleeping) */
                if (action == MENU_IDLE) { power_off(); break; }   /* battery critical */
                if (action != 0 || screen_failed() || !screen_close()) break;
                input_wait_release(); input_clear_events();
            }
            if (screen_failed()) break;
            selected = 0;
        }
    }
    ESP_LOGE(TAG, "Player stopped; panel off. Reset required.");
}

void app_main(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    /* A crash/watchdog must not create an unattended refresh/reboot loop. */
    if (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
        reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT ||
        reason == ESP_RST_BROWNOUT) {
        ESP_LOGE("inkboy", "Reset reason %d: refusing automatic start after a crash; power-cycle to retry", reason);
        /* A Wi-Fi update that crashes before it was confirmed goes back to the old firmware. */
        esp_ota_img_states_t st;
        if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
            st == ESP_OTA_IMG_PENDING_VERIFY) esp_ota_mark_app_invalid_rollback_and_reboot();
        return;
    }
    remote_start();
    battery_start();
    sound_init();
    run_player();
}
