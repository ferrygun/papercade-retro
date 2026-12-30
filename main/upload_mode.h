#pragma once
/* Sticky: Wi-Fi hotspot + web page for adding .gb files. Blocks until OK. */
#include <stdbool.h>
/* Returns true if at least one game was added. */
bool upload_mode_run(void);
/* SETTINGS > UPDATE FIRMWARE: same Wi-Fi connection, firmware-only page. */
void upload_mode_firmware(void);
