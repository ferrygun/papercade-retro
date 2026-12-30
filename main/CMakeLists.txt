idf_component_register(SRCS "app.c" "local_controller.c" "sticky_input.c" "sticky_touch.c" "display_config.c" "display_preset.c" "drive_counters.c" "fast_display.c" "game_session.c"
    "game_storage.c" "gray_motion.c" "gray_plan.c" "gray_plan_parallel.c" "gray_profile.c" "gray_settings_ui.c"
    "latest_frame.c" "menu.c" "power.c" "preset_json.c" "preset_store.c" "preset_ui.c" "screen.c" "screen_draw.c" "settings_ui.c" "upload_mode.c" "qrcodegen.c" "remote.c" "battery.c" "sound.c"
    INCLUDE_DIRS "." PRIV_REQUIRES app_update esp_app_format esp_driver_usb_serial_jtag esp_driver_uart esp_wifi esp_netif esp_event esp_http_server lwip REQUIRES espressif__cjson game_audio nvs_flash fatfs wear_levelling esp32-gameboy ssd1681_fast esp_timer esp_driver_gpio esp_driver_ledc esp_driver_i2c esp_hw_support)

if(INKBOY_DIAGNOSTICS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE INKBOY_DIAGNOSTICS=1)
    target_sources(${COMPONENT_LIB} PRIVATE "diagnostics.c")
endif()
