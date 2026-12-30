/* Sticky: remote control over the USB serial cable, for testing from the Mac.
 *
 *   rc ping                      -> RC_PONG
 *   rc press A+RIGHT 200         hold game buttons for N ms (A B UP DOWN LEFT RIGHT START SELECT)
 *   rc key up|down|ok|hold       side buttons (hold = long OK press)
 *   rc tap                       a tap anywhere on the screen
 *   rc shot                      dump the 200x200 screen canvas as hex (RC_SHOT lines)
 *   rc epd <0-3> [temp hex]      screen speed experiment (see ssd1677_sticky.c)
 *
 * It only injects inputs and reads the screen; it cannot change files or settings.
 */
#include "game_storage.h"
#include "remote.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gb_emulator.h"
#include "input.h"
#include "screen.h"
#include "screen_draw.h"
#include "nes_core.h"
#include "snes_core.h"
#include "battery.h"
#include "ssd1681_fast.h"
#include "sticky_touch.h"

static const char *TAG = "remote";

static uint8_t parse_buttons(char *names)
{
    static const struct { const char *name; uint8_t bit; } map[] = {
        {"A", GB_BTN_A}, {"B", GB_BTN_B}, {"UP", GB_BTN_UP}, {"DOWN", GB_BTN_DOWN},
        {"LEFT", GB_BTN_LEFT}, {"RIGHT", GB_BTN_RIGHT}, {"START", GB_BTN_START}, {"SELECT", GB_BTN_SELECT},
    };
    uint8_t mask = 0;
    for (char *save = NULL, *tok = strtok_r(names, "+,", &save); tok; tok = strtok_r(NULL, "+,", &save))
        for (size_t i = 0; i < sizeof map / sizeof map[0]; ++i)
            if (!strcasecmp(tok, map[i].name)) mask |= map[i].bit;
    return mask;
}

static void screenshot(void)
{
    const uint8_t *p = screen_panel();
    printf("RC_SHOT_BEGIN,200,200\n");
    for (unsigned row = 0; row < SSD1681_FRAME_BYTES / 100; ++row) {
        char hex[201];
        for (unsigned i = 0; i < 100; ++i) snprintf(hex + i * 2, 3, "%02x", p[row * 100 + i]);
        printf("RC_SHOT,%u,%s\n", row, hex);
    }
    printf("RC_SHOT_END\n");
    fflush(stdout);
}

static void command(char *line)
{
    char arg[64] = {0};
    unsigned ms = 0;
    ESP_LOGI(TAG, "RC_COMMAND,%s", line);
    if (!strcmp(line, "rc ping")) printf("RC_PONG\n");
    else if (sscanf(line, "rc press %63s %u", arg, &ms) == 2 && ms <= 10000) {
        sticky_touch_inject(parse_buttons(arg), ms);
        printf("RC_OK,press\n");
    } else if (sscanf(line, "rc key %63s", arg) == 1) {
        unsigned ev = !strcmp(arg, "up") ? INPUT_PREVIOUS : !strcmp(arg, "down") ? INPUT_NEXT :
                      !strcmp(arg, "ok") ? INPUT_SELECT : !strcmp(arg, "hold") ? INPUT_BACK : INPUT_NONE;
        if (ev != INPUT_NONE) { input_inject_event(ev); printf("RC_OK,key\n"); }
        else printf("RC_ERR,key\n");
    } else if (!strcmp(line, "rc tap")) { sticky_touch_inject_tap(); printf("RC_OK,tap\n"); }
    else if (!strcmp(line, "rc shot")) screenshot();
    else if (!strcmp(line, "rc nesrom")) {   /* debugging: loaded NES file as hex (prints header + PRG + CHR) */
        const uint8_t *h = nes_rom_header();
        if (!h) printf("RC_ROM_NONE\n");
        else {
            const size_t len = 16 + (size_t)h[4] * 16384 + (size_t)h[5] * 8192 + ((h[6] & 4) ? 512 : 0);
            char hex[129];
            printf("RC_ROM_BEGIN,%u\n", (unsigned)len);
            for (size_t o = 0; o < len; o += 64) {
                const size_t n = len - o < 64 ? len - o : 64;
                for (size_t i = 0; i < n; ++i) snprintf(hex + i * 2, 3, "%02x", h[o + i]);
                printf("RC_ROM,%u,%s\n", (unsigned)o, hex);
                if ((o & 4095) == 4032) vTaskDelay(1);
            }
            printf("RC_ROM_END\n");
        }
    }
    else if (!strcmp(line, "rc nesshot")) {   /* NES picture as shades 0..3, 256x240, 2 bits per pixel */
        const bool snes = gb_emulator_active_system() == GB_SYSTEM_SNES;   /* SNES uses the same picture format */
        const uint8_t *const volatile *pp = snes ? snes_display_indices() : nes_display_indices();
        const uint8_t *pic = pp ? *pp : NULL, *shade = snes ? snes_shades() : nes_shades(), *h = snes ? NULL : nes_rom_header();
        if (h) printf("RC_NES_HEADER,%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                      h[0],h[1],h[2],h[3],h[4],h[5],h[6],h[7],h[8],h[9],h[10],h[11],h[12],h[13],h[14],h[15]);
        if (!pic) printf("RC_NES_NONE\n");
        else {
            char hex[129];
            printf("RC_NES_BEGIN,256,240\n");
            for (unsigned y = 0; y < 240; ++y) {
                for (unsigned b = 0; b < 64; ++b) {
                    uint8_t v = 0;
                    for (unsigned k = 0; k < 4; ++k) v |= (uint8_t)((shade[pic[y * 256 + b * 4 + k] & 63] & 3) << (6 - 2 * k));
                    snprintf(hex + b * 2, 3, "%02x", v);
                }
                printf("RC_NES,%u,%s\n", y, hex);
                if ((y & 15) == 15) vTaskDelay(1);
            }
            printf("RC_NES_END\n");
        }
    }
    else if (!strcmp(line, "rc hishot")) {   /* 400x400 menu as the screen shows it: canvas 2x + sharp text */
        const uint8_t *c = screen_panel(), *t = screen_draw_text_layer();
        printf("RC_HI_BEGIN,400,400\n");
        char hex[101];
        for (unsigned Y = 0; Y < 400; ++Y) {
            for (unsigned b = 0; b < 50; ++b) {
                uint8_t v = 0;
                for (unsigned k = 0; k < 8; ++k) {
                    const unsigned X = b * 8 + k;
                    bool white = (c[(Y / 2) * 25 + (X / 2) / 8] & (0x80u >> ((X / 2) & 7))) != 0;
                    if (t && (t[Y * 50 + b] & (0x80u >> k))) white = !white;
                    if (!white) v |= (uint8_t)(0x80u >> k);
                }
                snprintf(hex + b * 2, 3, "%02x", v);
            }
            printf("RC_HI,%u,%s\n", Y, hex);
            if ((Y & 15) == 15) vTaskDelay(1);
        }
        printf("RC_HI_END\n");
    }
    else if (!strcmp(line, "rc battlog")) battery_print_history();
    else if (sscanf(line, "rc qmenu %u", &ms) == 1) { ssd1681_set_quick_menus(ms != 0); printf("RC_OK,qmenu\n"); }
    else if (sscanf(line, "rc snes %63s %u", arg, &ms) == 2) { snes_debug_set(arg, (int)ms); printf("RC_OK,snes\n"); }
    else if (sscanf(line, "rc temp %u", &ms) == 1) {   /* decimal, e.g. rc temp 90 */
        seeed_epaper_ssd1677_set_fast(3, (int)ms);
        printf("RC_OK,temp\n");
    }
    else if (!strcmp(line, "rc cpu")) {                 /* racy read of a running core: fine for debugging */
        char text[256];
        for (int i = 0; i < 5; ++i) { gb_emulator_debug(text, sizeof text); printf("%s\n", text); vTaskDelay(pdMS_TO_TICKS(7)); }
    }
    else if (sscanf(line, "rc verbose %u", &ms) == 1) { remote_set_verbose(ms != 0); printf("RC_OK,verbose\n"); }
    else if (sscanf(line, "rc light %u", &ms) == 1) { ssd1681_set_tone(ms, 99, -1); printf("RC_OK,light\n"); }
    else if (sscanf(line, "rc dark %u", &ms) == 1) { ssd1681_set_tone(99, ms, -1); printf("RC_OK,dark\n"); }
    else if (sscanf(line, "rc cluster %u", &ms) == 1) { ssd1681_set_tone(99, 99, (int)ms); printf("RC_OK,cluster\n"); }
    else if (!strncmp(line, "rc tone ", 8)) {         /* rc tone <light> <dark> [cluster 0/1] */
        unsigned light = 99, dark = 99; int cluster = -1;
        sscanf(line + 8, "%u %u %d", &light, &dark, &cluster);
        ssd1681_set_tone(light, dark, cluster);
        printf("RC_OK,tone\n");
    }
    else if (sscanf(line, "rc wig %u", &ms) == 1) { seeed_epaper_ssd1677_set_wiggle((int)ms, -1, -1); printf("RC_OK,wig\n"); }
    else if (sscanf(line, "rc wigf %u", &ms) == 1) { seeed_epaper_ssd1677_set_wiggle(-1, (int)ms, -1); printf("RC_OK,wigf\n"); }
    else if (sscanf(line, "rc wiga %u", &ms) == 1) { seeed_epaper_ssd1677_set_wiggle(-1, -1, (int)ms); printf("RC_OK,wiga\n"); }
    else if (sscanf(line, "rc cgb %u", &ms) == 1) { gb_emulator_set_cgb_lift((int)ms); printf("RC_OK,cgb,%u\n", ms); }
    else if (sscanf(line, "rc sd %u", &ms) == 1) { game_storage_sd_test(ms); printf("RC_OK,sd\n"); }
    else if (sscanf(line, "rc trail %u", &ms) == 1) { ssd1681_set_trail_fix(ms % 3, ms >= 3); printf("RC_OK,trail\n"); }
    else if (sscanf(line, "rc win %u", &ms) == 1) { ssd1681_set_window_upload(ms != 0); printf("RC_OK,win\n"); }
    else if (sscanf(line, "rc levels %u", &ms) == 1) { ssd1681_set_levels(ms); printf("RC_OK,levels,%u\n", ms >= 17 ? 17u : 4u); }
    else if (sscanf(line, "rc smooth %u", &ms) == 1) { ssd1681_set_smooth(ms != 0); printf("RC_OK,smooth,%u\n", ms != 0); }
    else if (sscanf(line, "rc settle %u", &ms) == 1) { ssd1681_set_settle(ms); printf("RC_OK,settle,%u\n", ms > 12 ? 12u : ms); }
    else if (!strncmp(line, "rc ltone ", 9)) {        /* rc ltone <light> <dark>: 17-level darkness */
        unsigned light = 99, dark = 99;
        sscanf(line + 9, "%u %u", &light, &dark);
        ssd1681_set_level_tone(light, dark);
        printf("RC_OK,ltone\n");
    }
    else if (sscanf(line, "rc testcard %u", &ms) == 1) { ssd1681_set_testcard(ms != 0); printf("RC_OK,testcard,%u\n", ms != 0); }
    else if (sscanf(line, "rc shade %u", &ms) == 1) { ssd1681_set_halftone(ms != 0); printf("RC_OK,shade\n"); }
    else if (sscanf(line, "rc lutn %u", &ms) == 1) { seeed_epaper_ssd1677_set_custom((int)ms, -1, -1, -1); printf("RC_OK,lutn\n"); }
    else if (sscanf(line, "rc touch %u", &ms) == 1) { seeed_epaper_ssd1677_set_custom(-1, (int)ms, -1, -1); printf("RC_OK,touch\n"); }
    else if (sscanf(line, "rc fr %u", &ms) == 1) { seeed_epaper_ssd1677_set_custom(-1, -1, (int)ms, -1); printf("RC_OK,fr\n"); }
    else if (sscanf(line, "rc clean %u", &ms) == 1) { seeed_epaper_ssd1677_set_custom(-1, -1, -1, (int)ms); printf("RC_OK,clean\n"); }
    else if (!strncmp(line, "rc epd ", 7)) {
        unsigned level = 0, temp = 0;
        sscanf(line + 7, "%u %x", &level, &temp);
        seeed_epaper_ssd1677_set_fast((int)level, (int)temp);
        printf("RC_OK,epd\n");
    }
    else printf("RC_ERR,unknown\n");
    fflush(stdout);
}

static void remote_task(void *unused)
{
    (void)unused;
    char line[96];
    unsigned length = 0;
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, pdMS_TO_TICKS(50)) <= 0) continue;
        if (c == '\n' || c == '\r') {
            line[length] = 0;
            if (length) command(line);
            length = 0;
        } else if (length < sizeof line - 1) line[length++] = (char)c;
        else length = 0;
    }
}

/* Per-frame logs cost ~50 ms per screen update on the 115200-baud cable, so they
 * are off by default; "rc verbose 1" brings them back for debugging. */
void remote_set_verbose(bool on)
{
    static const char *const tags[] = {"frame", "fast_display", "sticky_display", "ssd1677", "sticky_touch"};
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; ++i)
        esp_log_level_set(tags[i], on ? ESP_LOG_INFO : ESP_LOG_WARN);
}

void remote_start(void)
{
    if (!uart_is_driver_installed(UART_NUM_0) &&
        uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0) != ESP_OK) {
        ESP_LOGW(TAG, "RC_UNAVAILABLE");
        return;
    }
    remote_set_verbose(false);
    xTaskCreate(remote_task, "remote", 4096, NULL, 2, NULL);
    ESP_LOGI(TAG, "RC_READY");
}
