#include "game_storage.h"
#include "rom_file.h"
#include "snes_core.h"
#include "gb_emulator.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "sdmmc_cmd.h"
#include <string.h>
#include <strings.h>
#include "save_file.h"
#include "state_file.h"
#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

#define ROOT "/games"
#define ROM_DIR ROOT "/roms"
static const char *TAG = "storage";
#define SD_SAVE_DIR ROOT "/sd"          /* saves/checkpoints of memory-card games stay on the Sticky */
#define SD_ROOT "/sdcard"
static wl_handle_t storage = WL_INVALID_HANDLE;

/* ---- Memory card (SPI2, shared with the screen; CS GPIO8) ----------------
 * Mounted only while listing, loading or deleting, then released, so the
 * screen has the bus to itself during play and pulling the card is harmless.
 * Card games carry a marker byte in front of the file name:
 * 0x01 = card root, 0x02 = card "roms" folder. */
enum { SD_MARK_ROOT = 1, SD_MARK_ROMS = 2, PIN_SD_CS = 8 };
static sdmmc_card_t *sd_card;
static bool sd_held;
static bool sd_no_memory;   /* the last mount failed only because internal RAM was short */
static void note_card_space_hook(void);
static void space_card_hook_reset(void);   /* upload page keeps the card mounted while it is open */

static void sd_deselect(void)
{
    const gpio_config_t cs = {.pin_bit_mask = 1ULL << PIN_SD_CS, .mode = GPIO_MODE_OUTPUT,
                              .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&cs);
    gpio_set_level(PIN_SD_CS, 1);
}

static int sd_khz = 20000;
/* The card shares SPI2 with the screen. The screen driver normally sets the bus
 * up, but right after waking (WAKE INTO GAME) no screen is open yet, so set it
 * up here with the screen's exact settings; the screen then reuses it. */
static void sd_bus_ready(void)
{
    const spi_bus_config_t bus = {.mosi_io_num = 14, .miso_io_num = 12, .sclk_io_num = 13,
                                  .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 800 * 480 / 8};
    esp_log_level_set("spi", ESP_LOG_NONE);   /* "already initialized" is the normal case */
    const esp_err_t e = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    esp_log_level_set("spi", ESP_LOG_INFO);
    if (e == ESP_OK) ESP_LOGI(TAG, "SD_BUS_STARTED");   /* ESP_ERR_INVALID_STATE = already up */
    else if (e != ESP_ERR_INVALID_STATE) ESP_LOGW(TAG, "SD_BUS_START_FAILED,%s", esp_err_to_name(e));
}
/* GPIO10 switches the card's power (found by testing; not in Seeed's pin list).
 * On only while the card is in use; off saves battery and keeps it off the bus. */
static void sd_power(bool on)
{
    static bool powered;
    if (on == powered) return;
    const gpio_config_t pwr = {.pin_bit_mask = 1ULL << 10, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&pwr);
    gpio_set_level(10, on);
    powered = on;
    if (on) vTaskDelay(pdMS_TO_TICKS(50));   /* let the card's supply settle */
}
static bool sd_mount(void)
{
    if (sd_card) return true;
    gpio_set_pull_mode(12, GPIO_PULLUP_ONLY);   /* card MISO needs a pull-up */
    sd_bus_ready();
    sd_power(true);
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    host.max_freq_khz = sd_khz;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = PIN_SD_CS;
    slot.host_id = SPI2_HOST;
    const esp_vfs_fat_mount_config_t mount = {
        .format_if_mount_failed = false, .max_files = 3, .allocation_unit_size = 16 * 1024,
    };
    const int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &slot, &mount, &sd_card);
    if (err == ESP_ERR_INVALID_STATE) {
        /* The bus was not up (the screen had just released it): start it and try once more. */
        ESP_LOGW(TAG, "SD_RETRY_BUS");
        sd_card = NULL;
        vTaskDelay(pdMS_TO_TICKS(20));
        sd_bus_ready();
        err = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &slot, &mount, &sd_card);
    }
    sd_no_memory = err == ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        sd_card = NULL; sd_deselect(); sd_power(false);
        ESP_LOGI(TAG, "SD_ABSENT,error,%s,us,%lld", esp_err_to_name(err), (long long)(esp_timer_get_time() - t0));
        return false;
    }
    ESP_LOGI(TAG, "SD_MOUNTED,mb,%llu,us,%lld",
             (unsigned long long)((uint64_t)sd_card->csd.capacity * sd_card->csd.sector_size / (1024 * 1024)),
             (long long)(esp_timer_get_time() - t0));
    return true;
}

static void sd_unmount(void)
{
    if (!sd_card || sd_held) return;
    esp_vfs_fat_sdcard_unmount(SD_ROOT, sd_card);
    sd_card = NULL;
    sd_deselect();
    sd_power(false);
}

void game_storage_sd_idle(void) { sd_deselect(); }

bool game_storage_card_hold(bool on)
{
    if (on) { sd_held = sd_mount(); return sd_held; }
    sd_held = false; sd_unmount(); return false;
}
bool game_storage_card_present(void) { return sd_card != NULL; }
bool game_storage_card_no_memory(void) { return sd_no_memory; }

/* Remote test: log the bus pins, then try a mount at the given speed (kHz). */
void game_storage_sd_test(unsigned khz)
{
    ESP_LOGI(TAG, "SD_TEST_PINS,cs8,%d,miso12,%d,sck13,%d,mosi14,%d,epdcs15,%d,epden47,%d",
             gpio_get_level(8), gpio_get_level(12), gpio_get_level(13), gpio_get_level(14),
             gpio_get_level(15), gpio_get_level(47));
    sd_held = false; sd_unmount();
    if (khz == 38 || khz == 47 || khz == 42) {   /* try switching a rail on first */
        gpio_set_direction((gpio_num_t)khz, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)khz, 1);
        vTaskDelay(pdMS_TO_TICKS(250));
        ESP_LOGI(TAG, "SD_TEST_RAIL_ON,%u", khz);
        khz = 400;
    }

    /* 3xx / 4xx: weak pull-up / pull-down on GPIO xx (safe: never drives), then probe.
     * Looks for a card power switch the docs do not list. */
    if ((khz >= 300 && khz < 349) || (khz >= 400 && khz < 449 && khz != 400)) {
        const gpio_num_t pin = (gpio_num_t)(khz % 100);
        gpio_reset_pin(pin);
        gpio_set_direction(pin, GPIO_MODE_INPUT);
        gpio_set_pull_mode(pin, khz < 400 ? GPIO_PULLUP_ONLY : GPIO_PULLDOWN_ONLY);
        vTaskDelay(pdMS_TO_TICKS(300));
        ESP_LOGI(TAG, "SD_TEST_PULL,pin,%d,%s,level,%d", (int)pin, khz < 400 ? "up" : "down", gpio_get_level(pin));
        sd_deselect();
        ESP_LOGI(TAG, "SD_TEST_PULL_MOUNT,%d", sd_mount()); sd_unmount();
        gpio_set_pull_mode(pin, GPIO_FLOATING);
        return;
    }
    if (khz) sd_khz = (int)khz;
    const bool ok = sd_mount();
    ESP_LOGI(TAG, "SD_TEST,khz,%d,mounted,%d,real_khz,%d", sd_khz, ok, ok ? sd_card->real_freq_khz : 0);
    if (ok) {   /* timed read of the first game file in roms/, checksummed, so speed and errors show */
        DIR *dir = opendir(SD_ROOT "/roms");
        struct dirent *e;
        char path[GAME_PATH_BYTES] = "";
        while (dir && (e = readdir(dir))) if (e->d_name[0] != '.') { snprintf(path, sizeof path, SD_ROOT "/roms/%s", e->d_name); break; }
        if (dir) closedir(dir);
        FILE *f = path[0] ? fopen(path, "rb") : NULL;
        uint8_t *buf = f ? heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
        if (f && buf) {
            const int64_t t0 = esp_timer_get_time();
            size_t total = 0, n; uint32_t sum = 0;
            while ((n = fread(buf, 1, 32768, f)) > 0) { total += n; for (size_t i = 0; i < n; i += 64) sum += buf[i]; }
            const int64_t us = esp_timer_get_time() - t0;
            ESP_LOGI(TAG, "SD_READ_TEST,khz,%d,file,%s,bytes,%u,us,%lld,kb_s,%lld,sum,%u", sd_khz, path, (unsigned)total,
                     (long long)us, us ? (long long)total * 1000 / us : 0, (unsigned)sum);
            /* Same amount straight from the card (64 sectors at a time), bypassing the file system. */
            const int64_t r0 = esp_timer_get_time();
            size_t done = 0; esp_err_t re = ESP_OK;
            for (unsigned blk = 2048; done < total && re == ESP_OK; blk += 64) { re = sdmmc_read_sectors(sd_card, buf, blk, 64); done += 64 * 512; }
            const int64_t rus = esp_timer_get_time() - r0;
            ESP_LOGI(TAG, "SD_RAW_TEST,khz,%d,bytes,%u,us,%lld,kb_s,%lld,result,%s", sd_khz, (unsigned)done, (long long)rus,
                     rus ? (long long)done * 1000 / rus : 0, esp_err_to_name(re));
        }
        if (f) fclose(f);
        heap_caps_free(buf);
    }
    sd_unmount();
}

/* Free space. The card numbers are remembered from the last time it was mounted. */
static bool space_card; static uint64_t space_cfree, space_ctotal;
static void note_card_space(void)
{
    uint64_t t = 0, f = 0;
    space_card = sd_card && esp_vfs_fat_info(SD_ROOT, &t, &f) == ESP_OK;
    space_cfree = space_card ? f : 0; space_ctotal = space_card ? t : 0;
}

void game_storage_space(game_storage_space_t *out, bool check_card)
{
    memset(out, 0, sizeof *out);
    if (game_storage_mount() == ESP_OK)
        out->sticky_ok = esp_vfs_fat_info(ROOT, &out->sticky_total, &out->sticky_free) == ESP_OK;
    if (check_card) {
        const bool was = sd_card != NULL;
        if (sd_mount()) note_card_space(); else space_card = false;
        if (!was) sd_unmount();
    }
    out->card = space_card; out->card_free = space_cfree; out->card_total = space_ctotal;
}

static volatile unsigned sd_format_mb;
unsigned game_storage_card_format_mb(void) { return sd_format_mb; }

/* Erase the memory card and make it FAT32 with a "roms" folder. */
esp_err_t game_storage_card_format(unsigned *size_gb_x10)
{
    if (size_gb_x10) *size_gb_x10 = 0;
    sd_format_mb = 0;
    sd_held = false; sd_unmount();
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    host.max_freq_khz = 20000;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = PIN_SD_CS;
    slot.host_id = SPI2_HOST;
    const esp_vfs_fat_mount_config_t mount = {
        .format_if_mount_failed = true, .max_files = 3, .allocation_unit_size = 32 * 1024,
    };
    const int64_t t0 = esp_timer_get_time();
    gpio_set_pull_mode(12, GPIO_PULLUP_ONLY);
    sd_bus_ready();
    sd_power(true);
    esp_err_t err = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &slot, &mount, &sd_card);
    if (err != ESP_OK) {
        sd_card = NULL; sd_deselect(); sd_power(false);
        ESP_LOGW(TAG, "SD_FORMAT_NO_CARD,error,%s", esp_err_to_name(err));
        return ESP_ERR_NOT_FOUND;
    }
    sd_format_mb = (unsigned)((uint64_t)sd_card->csd.capacity * sd_card->csd.sector_size / (1024 * 1024));
    err = esp_vfs_fat_sdcard_format(SD_ROOT, sd_card);
    if (err == ESP_OK) (void)mkdir(SD_ROOT "/roms", 0775);
    const uint64_t bytes = (uint64_t)sd_card->csd.capacity * sd_card->csd.sector_size;
    if (size_gb_x10) *size_gb_x10 = (unsigned)(bytes * 10 / 1000000000ull);
    ESP_LOGI(TAG, "SD_FORMAT,result,%s,mb,%llu,ms,%lld", esp_err_to_name(err),
             (unsigned long long)(bytes / (1024 * 1024)), (long long)((esp_timer_get_time() - t0) / 1000));
    sd_unmount();
    return err;
}
const char *game_storage_card_root(void) { return SD_ROOT; }

static bool is_sd(const game_entry_t *entry)
{
    return entry->name[0] == SD_MARK_ROOT || entry->name[0] == SD_MARK_ROMS;
}

/* ROM, save and checkpoint paths for internal and memory-card games. */
static bool entry_paths(const game_entry_t *entry, char rom[GAME_PATH_BYTES],
                        char save[GAME_PATH_BYTES], char state[GAME_PATH_BYTES])
{
    char rom_tmp[GAME_PATH_BYTES], save_tmp[GAME_PATH_BYTES];
    if (!rom) rom = rom_tmp;
    if (!save) save = save_tmp;
    if (!is_sd(entry)) {
        if (!game_catalog_paths(ROM_DIR, entry, rom, save)) return false;
        if (state && snprintf(state, GAME_PATH_BYTES, "%s.state", rom) >= GAME_PATH_BYTES) return false;
        return true;
    }
    game_entry_t plain = {0};
    snprintf(plain.name, sizeof plain.name, "%s", entry->name + 1);
    char card_rom[GAME_PATH_BYTES], unused[GAME_PATH_BYTES];
    if (!game_catalog_paths(entry->name[0] == SD_MARK_ROOT ? SD_ROOT : SD_ROOT "/roms", &plain, card_rom, unused))
        return false;
    char local_rom[GAME_PATH_BYTES];
    if (!game_catalog_paths(SD_SAVE_DIR, &plain, local_rom, save)) return false;
    if (state && snprintf(state, GAME_PATH_BYTES, "%s.state", local_rom) >= GAME_PATH_BYTES) return false;
    memcpy(rom, card_rom, GAME_PATH_BYTES);
    return true;
}

static esp_err_t state_error(state_file_status_t status)
{
    switch (status) {
    case STATE_FILE_OK: return ESP_OK;
    case STATE_FILE_MISSING: return ESP_ERR_NOT_FOUND;
    case STATE_FILE_WRONG_SIZE: return ESP_ERR_INVALID_SIZE;
    case STATE_FILE_WRONG_ROM: return ESP_ERR_NOT_SUPPORTED;
    case STATE_FILE_INVALID: return ESP_ERR_INVALID_CRC;
    default: return ESP_FAIL;
    }
}

static bool state_path_for(const game_entry_t *entry, char path[GAME_PATH_BYTES])
{
    return entry_paths(entry, NULL, NULL, path);
}

/* Card games keep their checkpoint on the card ("states" folder): it writes much
 * faster than the Sticky's own flash (a SNES checkpoint took ~4 s there). Older
 * checkpoints on the Sticky are still found; without the card the Sticky is used. */
#define SD_STATE_DIR SD_ROOT "/states"
static bool card_state_path(const game_entry_t *entry, char path[GAME_PATH_BYTES])
{
    return is_sd(entry) && snprintf(path, GAME_PATH_BYTES, SD_STATE_DIR "/%s.state", entry->name + 1) < GAME_PATH_BYTES;
}
static void unlink_state(const char *path)
{
    char extra[GAME_PATH_BYTES + 8];
    static const char *const suffixes[] = {"", ".bak", ".tmp"};
    for (size_t i = 0; i < 3; ++i) { snprintf(extra, sizeof extra, "%s%s", path, suffixes[i]); unlink(extra); }
}

/* Saves live on the card too ("saves" folder, same file name as on the Sticky).
 * During play the save is written to the Sticky (the card shares the screen's
 * bus); on leaving the game it is copied to the card. A ".new" marker next to
 * the Sticky copy means it has not been copied yet, so it wins over the card. */
#define SD_SAVES_DIR SD_ROOT "/saves"
#define SD_COVER_DIR SD_ROOT "/covers"
#define SD_SHOT_DIR SD_ROOT "/screenshots"
static bool card_save_path(const game_entry_t *entry, char path[GAME_PATH_BYTES])
{
    char rom[GAME_PATH_BYTES], save[GAME_PATH_BYTES];
    if (!entry_paths(entry, rom, save, NULL)) return false;
    const char *base = strrchr(save, '/');
    base = base ? base + 1 : save;
    return snprintf(path, GAME_PATH_BYTES, SD_SAVES_DIR "/%s", base) < GAME_PATH_BYTES;
}
static void marker_path(const char *save, char out[GAME_PATH_BYTES + 4])
{
    snprintf(out, GAME_PATH_BYTES + 4, "%s.new", save);
}
static bool save_pending(const char *save)
{
    char m[GAME_PATH_BYTES + 4]; struct stat st;
    marker_path(save, m);
    return stat(m, &st) == 0;
}
/* Copy one file; a same-size copy already there is left alone. */
static esp_err_t copy_file(const char *from, const char *to)
{
    struct stat sf, st;
    if (stat(from, &sf) != 0 || !S_ISREG(sf.st_mode)) return ESP_ERR_NOT_FOUND;
    if (stat(to, &st) == 0 && st.st_size == sf.st_size) return ESP_ERR_INVALID_STATE;   /* already there */
    FILE *in = fopen(from, "rb");
    if (!in) return ESP_FAIL;
    char tmp[GAME_PATH_BYTES + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", to);
    FILE *out = fopen(tmp, "wb");
    uint8_t *buf = out ? heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    bool ok = buf != NULL;
    size_t n;
    while (ok && (n = fread(buf, 1, 32768, in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    heap_caps_free(buf);
    fclose(in);
    if (out && fclose(out) != 0) ok = false;
    if (ok) { unlink(to); ok = rename(tmp, to) == 0; }
    if (!ok) unlink(tmp);
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t game_storage_mount(void)
{
    if (storage != WL_INVALID_HANDLE) return ESP_OK;
    const esp_vfs_fat_mount_config_t mount = {
        .format_if_mount_failed = true,
        .max_files = 5,
        .allocation_unit_size = 4096,
    };
    esp_err_t error = esp_vfs_fat_spiflash_mount_rw_wl(
        ROOT, "storage", &mount, &storage);
    if (error == ESP_OK) { (void)mkdir(ROM_DIR, 0775); (void)mkdir(SD_SAVE_DIR, 0775); (void)mkdir(ROOT "/covers", 0775); (void)mkdir(ROOT "/shots", 0775); }
    return error;
}

const char *game_storage_root(void)
{
    return ROOT;
}

esp_err_t game_storage_close(void)
{
    if (storage == WL_INVALID_HANDLE) return ESP_OK;
    esp_err_t error = esp_vfs_fat_spiflash_unmount_rw_wl(ROOT, storage);
    if (error == ESP_OK) storage = WL_INVALID_HANDLE;
    return error;
}

static int compare_display(const void *a, const void *b)
{
    const char *x = ((const game_entry_t *)a)->name, *y = ((const game_entry_t *)b)->name;
    if (*x > 0 && *x < 32) ++x;
    if (*y > 0 && *y < 32) ++y;
    return strcasecmp(x, y);
}

esp_err_t game_storage_list(game_entry_t *entries, size_t capacity, size_t *count, bool *truncated)
{
    esp_err_t error = game_storage_mount();
    if (error != ESP_OK) return error;
    if (!game_catalog_scan(ROM_DIR, entries, capacity, count, truncated)) return ESP_FAIL;
    space_card_hook_reset();
    if (sd_mount()) {
        static const char *const dirs[] = {SD_ROOT, SD_ROOT "/roms"};
        static const char marks[] = {SD_MARK_ROOT, SD_MARK_ROMS};
        for (size_t d = 0; d < 2; ++d) {
            size_t found = 0; bool more = false;
            if (*count >= capacity) { *truncated = true; break; }
            if (!game_catalog_scan(dirs[d], entries + *count, capacity - *count, &found, &more)) continue;
            for (size_t i = 0; i < found; ++i) {
                game_entry_t *e = &entries[*count + i];
                memmove(e->name + 1, e->name, sizeof e->name - 1);
                e->name[0] = marks[d]; e->name[sizeof e->name - 1] = 0;
            }
            *count += found; *truncated |= more;
            ESP_LOGI(TAG, "SD_GAMES,dir,%s,count,%u", dirs[d], (unsigned)found);
        }
        note_card_space_hook();
        sd_unmount();
        /* A game that is on the Sticky and on the card is shown once: the card copy. */
        size_t kept = 0, dropped = 0;
        for (size_t i = 0; i < *count; ++i) {
            bool twin = false;
            if (!is_sd(&entries[i]))
                for (size_t j = 0; j < *count && !twin; ++j)
                    twin = is_sd(&entries[j]) && strcmp(entries[j].name + 1, entries[i].name) == 0;
            if (twin) { ++dropped; continue; }
            if (kept != i) entries[kept] = entries[i];
            ++kept;
        }
        *count = kept;
        if (dropped) ESP_LOGI(TAG, "GAMES_ON_BOTH,hidden,%u", (unsigned)dropped);
        qsort(entries, *count, sizeof *entries, compare_display);
    }
    return ESP_OK;
}

esp_err_t game_storage_read(const game_entry_t *entry, uint8_t **rom, size_t *size)
{
    *rom = NULL; *size = 0;
    char rom_path[GAME_PATH_BYTES], save_path[GAME_PATH_BYTES];
    if (storage == WL_INVALID_HANDLE || !entry_paths(entry, rom_path, save_path, NULL)) return ESP_ERR_INVALID_STATE;
    esp_err_t result;
    struct stat info;
    bool snes = false;
    const bool card = is_sd(entry);
    if (card && !sd_mount()) { result = sd_no_memory ? ESP_ERR_NO_MEM : ESP_ERR_NOT_FOUND; goto fail; }
    if (stat(rom_path, &info) != 0) { result = ESP_ERR_NOT_FOUND; goto fail; }
    {   /* Game Gear games are .gg files */
        const char *dot = strrchr(entry->name, '.');
        snes = dot && (!strcasecmp(dot, ".sfc") || !strcasecmp(dot, ".smc"));
        gb_emulator_select_system(dot && !strcasecmp(dot, ".gg") ? GB_SYSTEM_GAMEGEAR :
                                  dot && !strcasecmp(dot, ".nes") ? GB_SYSTEM_NES :
                                  snes ? GB_SYSTEM_SNES : GB_SYSTEM_GAMEBOY);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 16400 ||
        info.st_size > (snes ? SNES_MAX_ROM_BYTES : GB_MAX_ROM_BYTES)) {
        result = ESP_ERR_INVALID_SIZE; goto fail;
    }
    *size = info.st_size;
    /* Super Nintendo: Snes9x uses the ROM in place and needs 64 KB spare after it. */
    *rom = heap_caps_malloc(*size + (snes ? SNES_ROM_SPARE : 0), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!*rom) { result = ESP_ERR_NO_MEM; goto fail; }
    if (rom_file_read(rom_path, *rom, *size) != ROM_FILE_OK) { result = ESP_FAIL; goto fail; }
    if (!gb_emulator_validate_rom(*rom, *size)) { result = ESP_ERR_NOT_SUPPORTED; goto fail; }
    ESP_LOGI(TAG, "GAME_ROM_LOADED,path,%s,bytes,%zu,mapper,%02x,ram_code,%u",
             rom_path, *size, (*rom)[0x147], (*rom)[0x149]);   /* (header bytes are Game Boy only) */
    /* Keep mounted for autosaves; only this frontend task performs card I/O. */
    if (card) sd_unmount();
    return ESP_OK;
fail:
    if (card) sd_unmount();
    ESP_LOGW(TAG,"GAME_ROM_LOAD_FAILED,error,%s",esp_err_to_name(result));
    heap_caps_free(*rom); *rom = NULL; *size = 0;
    return result;
}

esp_err_t game_storage_load_save(const game_entry_t *entry, uint8_t *data, size_t size)
{
    char rom_path[GAME_PATH_BYTES], save_path[GAME_PATH_BYTES];
    if (storage == WL_INVALID_HANDLE || !size || !entry_paths(entry, rom_path, save_path, NULL)) return ESP_ERR_INVALID_STATE;
    char card_path[GAME_PATH_BYTES];
    if (!save_pending(save_path) && card_save_path(entry, card_path) && sd_mount()) {
        const rom_file_status_t cs = rom_file_read(card_path, data, size);
        sd_unmount();
        if (cs == ROM_FILE_OK) { ESP_LOGI(TAG, "SAVE_LOADED,bytes,%zu,card,1", size); return ESP_OK; }
    }
    rom_file_status_t status = rom_file_read(save_path, data, size);
    if (status != ROM_FILE_OK) {
        char backup_path[GAME_PATH_BYTES + 4];
        snprintf(backup_path, sizeof(backup_path), "%s.bak", save_path);
        rom_file_status_t backup = rom_file_read(backup_path, data, size);
        if (backup == ROM_FILE_OK) { ESP_LOGW(TAG, "Recovered backup save"); return ESP_OK; }
        if (status == ROM_FILE_MISSING && backup == ROM_FILE_MISSING) return ESP_ERR_NOT_FOUND;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "SAVE_LOADED,bytes,%zu", size);
    return ESP_OK;
}

esp_err_t game_storage_save(const game_entry_t *entry, const uint8_t *data, size_t size)
{
    char rom_path[GAME_PATH_BYTES], save_path[GAME_PATH_BYTES];
    if (storage == WL_INVALID_HANDLE || !size || !entry_paths(entry, rom_path, save_path, NULL)) return ESP_ERR_INVALID_STATE;
    if (!save_file_replace(save_path, data, size)) return ESP_FAIL;
    /* "not on the card yet" marker (reuses rom_path: the save worker's stack is small) */
    if (snprintf(rom_path, sizeof rom_path, "%s.new", save_path) < (int)sizeof rom_path) {
        FILE *f = fopen(rom_path, "wb");
        if (f) fclose(f);
    }
    ESP_LOGI(TAG, "SAVE_WRITTEN,bytes,%zu", size);
    return ESP_OK;
}

/* On leaving a game: put the Sticky's save on the card (ESP_OK also when
 * nothing needed copying; ESP_ERR_NOT_FOUND = no card). */
esp_err_t game_storage_save_to_card(const game_entry_t *entry)
{
    char rom_path[GAME_PATH_BYTES], save_path[GAME_PATH_BYTES], card_path[GAME_PATH_BYTES];
    if (storage == WL_INVALID_HANDLE || !entry_paths(entry, rom_path, save_path, NULL) ||
        !card_save_path(entry, card_path)) return ESP_ERR_INVALID_STATE;
    struct stat st;
    if (stat(save_path, &st) != 0) return ESP_OK;   /* game has no save */
    if (!sd_mount()) return ESP_ERR_NOT_FOUND;
    (void)mkdir(SD_SAVES_DIR, 0775);
    const int64_t t0 = esp_timer_get_time();
    esp_err_t e = copy_file(save_path, card_path);
    sd_unmount();
    if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) {
        char m[GAME_PATH_BYTES + 4];
        marker_path(save_path, m); unlink(m);
        ESP_LOGI(TAG, "SAVE_TO_CARD,bytes,%ld,copied,%d,us,%lld", (long)st.st_size, e == ESP_OK, (long long)(esp_timer_get_time() - t0));
        return ESP_OK;
    }
    ESP_LOGW(TAG, "SAVE_TO_CARD_FAILED,%s", esp_err_to_name(e));
    return e;
}

uint32_t game_storage_crc32(const void *data, size_t size)
{
    return state_file_crc32(data, size);
}

esp_err_t game_storage_save_state(const game_entry_t *entry, uint32_t rom_crc32,
                                  uint32_t rom_size, const uint8_t *payload,
                                  size_t payload_size)
{
    char path[GAME_PATH_BYTES], card_path[GAME_PATH_BYTES];
    if (storage == WL_INVALID_HANDLE || !state_path_for(entry, path)) return ESP_ERR_INVALID_STATE;
    const int64_t t0 = esp_timer_get_time();
    if (card_state_path(entry, card_path) && sd_mount()) {
        (void)mkdir(SD_STATE_DIR, 0775);
        state_file_status_t status = state_file_write(card_path, rom_crc32, rom_size, payload, payload_size);
        sd_unmount();
        if (status == STATE_FILE_OK) {
            unlink_state(path);   /* an older copy on the Sticky would be out of date */
            ESP_LOGI(TAG, "STATE_WRITTEN,bytes,%zu,card,1,us,%lld", payload_size, (long long)(esp_timer_get_time() - t0));
            return ESP_OK;
        }
        ESP_LOGW(TAG, "STATE_CARD_WRITE_FAILED,%d", (int)status);   /* fall back to the Sticky */
    }
    state_file_status_t status = state_file_write(path, rom_crc32, rom_size, payload, payload_size);
    if (status == STATE_FILE_OK) ESP_LOGI(TAG, "STATE_WRITTEN,bytes,%zu,card,0,us,%lld", payload_size, (long long)(esp_timer_get_time() - t0));
    return state_error(status);
}

esp_err_t game_storage_load_state(const game_entry_t *entry, uint32_t rom_crc32,
                                  uint32_t rom_size, uint8_t *payload,
                                  size_t capacity, size_t *got)
{
    char path[GAME_PATH_BYTES], card_path[GAME_PATH_BYTES];
    if (storage == WL_INVALID_HANDLE || !state_path_for(entry, path)) return ESP_ERR_INVALID_STATE;
    state_file_status_t status = STATE_FILE_MISSING;
    if (card_state_path(entry, card_path) && sd_mount()) {
        status = state_file_read_upto(card_path, rom_crc32, rom_size, payload, capacity, got);
        sd_unmount();
    }
    if (status == STATE_FILE_MISSING)   /* not on the card: an older one on the Sticky */
        status = state_file_read_upto(path, rom_crc32, rom_size, payload, capacity, got);
    if (status == STATE_FILE_OK) ESP_LOGI(TAG, "STATE_LOADED,bytes,%zu", *got);
    return state_error(status);
}

esp_err_t game_storage_has_state(const game_entry_t *entry, uint32_t rom_crc32,
                                 uint32_t rom_size, size_t exact_payload_size,
                                 bool *exists)
{
    if (!exists || !exact_payload_size || exact_payload_size > STATE_FILE_MAX_PAYLOAD)
        return ESP_ERR_INVALID_ARG;
    *exists = false;
    char path[GAME_PATH_BYTES];
    if (storage == WL_INVALID_HANDLE || !state_path_for(entry, path)) return ESP_ERR_INVALID_STATE;
    uint8_t *probe = malloc(exact_payload_size);
    if (!probe) return ESP_ERR_NO_MEM;
    size_t got = 0;   /* packed (SNES) checkpoints are smaller than the buffer size */
    char card_path[GAME_PATH_BYTES];
    state_file_status_t status = STATE_FILE_MISSING;
    if (card_state_path(entry, card_path) && sd_mount()) {
        status = state_file_read_upto(card_path, rom_crc32, rom_size, probe, exact_payload_size, &got);
        sd_unmount();
    }
    if (status == STATE_FILE_MISSING)
        status = state_file_read_upto(path, rom_crc32, rom_size, probe, exact_payload_size, &got);
    free(probe);
    if (status == STATE_FILE_MISSING) return ESP_OK;
    if (status == STATE_FILE_OK) *exists = true;
    return state_error(status);
}

/* Sticky: remove a game and every save/checkpoint file that belongs to it. */
esp_err_t game_storage_delete(const game_entry_t *entry)
{
    char rom_path[GAME_PATH_BYTES], save_path[GAME_PATH_BYTES], state_path[GAME_PATH_BYTES];
    char extra[GAME_PATH_BYTES + 16];
    esp_err_t error = game_storage_mount();
    if (error != ESP_OK) return error;
    if (!entry_paths(entry, rom_path, save_path, state_path)) return ESP_ERR_INVALID_ARG;
    const bool card = is_sd(entry);
    if (card && !sd_mount()) return ESP_ERR_NOT_FOUND;
    const int gone = unlink(rom_path);
    char card_state[GAME_PATH_BYTES];
    if (card && gone == 0 && card_state_path(entry, card_state)) unlink_state(card_state);
    if (card && gone == 0 && card_save_path(entry, card_state)) unlink_state(card_state);
    if (card) sd_unmount();
    if (gone != 0) return ESP_FAIL;
    static const char *const suffixes[] = {"", ".bak", ".tmp"};
    for (size_t i = 0; i < 3; ++i) {
        snprintf(extra, sizeof extra, "%s%s", save_path, suffixes[i]); unlink(extra);
        snprintf(extra, sizeof extra, "%s%s", state_path, suffixes[i]); unlink(extra);
    }
    snprintf(extra, sizeof extra, "%s.new", save_path); unlink(extra);
    ESP_LOGI(TAG, "GAME_DELETED,path,%s", rom_path);
    return ESP_OK;
}

bool game_storage_is_card_game(const game_entry_t *entry) { return is_sd(entry); }

bool game_storage_paths(const game_entry_t *entry, char rom[GAME_PATH_BYTES], char save[GAME_PATH_BYTES])
{
    return entry_paths(entry, rom, save, NULL);
}

bool game_storage_exists(const game_entry_t *entry)
{
    if (is_sd(entry)) return true;   /* the card is not watched; assume it is still there */
    char rom_path[GAME_PATH_BYTES], save_path[GAME_PATH_BYTES];
    struct stat st;
    return entry_paths(entry, rom_path, save_path, NULL) && stat(rom_path, &st) == 0;
}

static void note_card_space_hook(void) { note_card_space(); }
static void space_card_hook_reset(void) { space_card = false; }

/* Covers: 192x192 1-bit pictures made by the phone page, kept on the Sticky. */
bool game_storage_cover_path(const char *name, char *out, size_t n)
{
    if (!name || !name[0]) return false;
    if (*name > 0 && *name < 32) ++name;
    return snprintf(out, n, ROOT "/covers/%s.cov", name) < (int)n;
}

bool game_storage_cover_load(const game_entry_t *entry, uint8_t *bits, size_t size)
{
    char path[GAME_PATH_BYTES + 16];
    const char *name = entry->name + (entry->name[0] > 0 && entry->name[0] < 32);
    if (snprintf(path, sizeof path, SD_COVER_DIR "/%s.cov", name) < (int)sizeof path && sd_mount()) {
        FILE *f = fopen(path, "rb");
        const bool ok = f && fread(bits, 1, size, f) == size;
        if (f) fclose(f);
        sd_unmount();
        if (ok) return true;
    }
    if (!game_storage_cover_path(entry->name, path, sizeof path)) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    const bool ok = fread(bits, 1, size, f) == size;
    fclose(f);
    return ok;
}

/* COPY TO CARD: every game, save, checkpoint, cover and screenshot on the
 * Sticky goes to the card. Nothing is deleted; same-size copies are skipped. */
static volatile unsigned copy_done, copy_total;
static char copy_name[GAME_NAME_BYTES];
void game_storage_copy_progress(unsigned *done, unsigned *total, char *name, size_t n)
{
    *done = copy_done; *total = copy_total;
    if (name) snprintf(name, n, "%s", copy_name);
}
typedef struct { const char *dir; int kind; } copy_src_t;   /* kind: 0 games folder (mixed), 1 saves folder, 2 covers, 3 shots */
static const char *copy_target(int kind, const char *fname)
{
    const char *dot = strrchr(fname, '.');
    if (kind == 2) return SD_COVER_DIR;
    if (kind == 3) return SD_SHOT_DIR;
    if (dot && !strcasecmp(dot, ".sav")) return SD_SAVES_DIR;
    if (dot && !strcasecmp(dot, ".state")) return SD_STATE_DIR;
    if (dot && (!strcasecmp(dot, ".bak") || !strcasecmp(dot, ".tmp") || !strcasecmp(dot, ".new"))) return NULL;
    return kind == 0 ? SD_ROOT "/roms" : NULL;
}
esp_err_t game_storage_copy_to_card(unsigned *copied, unsigned *skipped, unsigned *failed)
{
    static const copy_src_t sources[] = {{ROM_DIR, 0}, {SD_SAVE_DIR, 1}, {ROOT "/covers", 2}, {ROOT "/shots", 3}};
    *copied = *skipped = *failed = 0;
    copy_done = copy_total = 0; copy_name[0] = 0;
    if (game_storage_mount() != ESP_OK) return ESP_ERR_INVALID_STATE;
    if (!sd_mount()) return ESP_ERR_NOT_FOUND;
    static const char *const dirs[] = {SD_ROOT "/roms", SD_SAVES_DIR, SD_STATE_DIR, SD_COVER_DIR, SD_SHOT_DIR};
    for (size_t i = 0; i < 5; ++i) (void)mkdir(dirs[i], 0775);
    const int64_t t0 = esp_timer_get_time();
    for (int pass = 0; pass < 2; ++pass) {   /* pass 0 counts, pass 1 copies */
        for (size_t si = 0; si < sizeof sources / sizeof *sources; ++si) {
            DIR *dir = opendir(sources[si].dir);
            struct dirent *e;
            while (dir && (e = readdir(dir))) {
                if (e->d_name[0] == '.' || !copy_target(sources[si].kind, e->d_name)) continue;
                if (pass == 0) { ++copy_total; continue; }
                char from[GAME_PATH_BYTES], to[GAME_PATH_BYTES];
                if (snprintf(from, sizeof from, "%s/%s", sources[si].dir, e->d_name) >= (int)sizeof from ||
                    snprintf(to, sizeof to, "%s/%s", copy_target(sources[si].kind, e->d_name), e->d_name) >= (int)sizeof to) {
                    ++*failed; ++copy_done; continue;
                }
                snprintf(copy_name, sizeof copy_name, "%s", e->d_name);
                const esp_err_t r = copy_file(from, to);
                if (r == ESP_OK) ++*copied; else if (r == ESP_ERR_INVALID_STATE) ++*skipped; else ++*failed;
                ESP_LOGI(TAG, "COPY_TO_CARD,file,%s,result,%s", to, r == ESP_OK ? "copied" : r == ESP_ERR_INVALID_STATE ? "same" : esp_err_to_name(r));
                if (r == ESP_OK || r == ESP_ERR_INVALID_STATE) {
                    const char *dot = strrchr(e->d_name, '.');
                    if (dot && !strcasecmp(dot, ".sav")) { char m[GAME_PATH_BYTES + 4]; marker_path(from, m); unlink(m); }
                }
                ++copy_done;
            }
            if (dir) closedir(dir);
        }
    }
    note_card_space();
    sd_unmount();
    ESP_LOGI(TAG, "COPY_TO_CARD_DONE,copied,%u,same,%u,failed,%u,ms,%lld", *copied, *skipped, *failed,
             (long long)((esp_timer_get_time() - t0) / 1000));
    return *failed ? ESP_FAIL : ESP_OK;
}

/* Screenshot folder: the card when it can be mounted, else the Sticky. Caller unmounts. */
const char *game_storage_shot_dir(bool *on_card)
{
    *on_card = sd_mount();
    if (*on_card) { (void)mkdir(SD_ROOT "/screenshots", 0775); return SD_ROOT "/screenshots"; }
    return ROOT "/shots";
}
void game_storage_card_release(void) { sd_unmount(); }
