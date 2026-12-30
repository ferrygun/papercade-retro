#pragma once
#include <stdbool.h>
#include "nvs.h"

void settings_ui_init(nvs_handle_t settings);
void settings_ui_load_display(void);
void settings_ui_load_toggles(void);
bool settings_ui_sound_enabled(void);
void settings_ui_open(void);

/* EXTRAS (SETTINGS > EXTRAS), each on by default and saved. */
typedef enum { EXTRA_WAKE_INTO_GAME, EXTRA_SLEEP_SCREEN, EXTRA_LOW_BATTERY_OFF, EXTRA_TEMP_TUNING,
               EXTRA_COVERS, EXTRA_SOUNDS, EXTRA_COUNT } extra_t;
bool settings_extra(extra_t e);
