#pragma once
#include "esp_err.h"
#include <time.h>
#include <stdbool.h>

/* Reads the Sticky's BQ27220 fuel gauge (I2C1: SDA 1, SCL 0, address 0x55) and
 * the USB/charge pins every 20 s, and hands the result to the display
 * (ssd1681_set_battery). Safe to call once at boot. */
esp_err_t battery_start(void);

/* PCF8563 clock chip: battery_start() copies its time to the system clock at
 * boot; clock_chip_save() stores a new time (UTC) when the phone sets it. */
void clock_chip_save(time_t t);

/* Latest readings (updated every 20 s by battery_start's task). */
int battery_percent(void);          /* -1 = unknown */
bool battery_on_usb(void);
bool battery_critical(void);        /* <= 5 % on battery for two readings in a row */
int battery_temperature_c10(void);  /* SHT40, 0.1 C units; -1000 = unknown */
/* Minutes of play left on battery, or (on USB, *to_full = true) minutes until full.
 * -1 = not known yet (needs ~40 s of steady readings). */
int battery_minutes(bool *to_full);
int battery_millivolts(void);       /* -1 = unknown */
int battery_average_ma(void);       /* negative while running on battery */
void battery_print_history(void);   /* "rc battlog": last 32 readings */
