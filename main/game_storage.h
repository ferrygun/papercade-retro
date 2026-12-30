#pragma once
#include "esp_err.h"
#include "game_catalog.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
esp_err_t game_storage_mount(void);
const char *game_storage_root(void);
esp_err_t game_storage_close(void);
esp_err_t game_storage_list(game_entry_t *entries, size_t capacity, size_t *count, bool *truncated);
esp_err_t game_storage_read(const game_entry_t *entry, uint8_t **rom, size_t *size);
esp_err_t game_storage_load_save(const game_entry_t *entry, uint8_t *data, size_t size);
esp_err_t game_storage_save(const game_entry_t *entry, const uint8_t *data, size_t size);
uint32_t game_storage_crc32(const void *data, size_t size);
esp_err_t game_storage_save_state(const game_entry_t *entry, uint32_t rom_crc32,
                                  uint32_t rom_size, const uint8_t *payload,
                                  size_t payload_size);
esp_err_t game_storage_load_state(const game_entry_t *entry, uint32_t rom_crc32,
                                  uint32_t rom_size, uint8_t *payload,
                                  size_t capacity, size_t *got);   /* any size up to capacity */
esp_err_t game_storage_has_state(const game_entry_t *entry, uint32_t rom_crc32,
                                 uint32_t rom_size, size_t exact_payload_size,
                                 bool *exists);
/* Sticky: delete a game file plus its saves and checkpoints. */
esp_err_t game_storage_delete(const game_entry_t *entry);
/* Sticky: memory-card games (shown with the internal ones). */
bool game_storage_is_card_game(const game_entry_t *entry);
bool game_storage_exists(const game_entry_t *entry);
/* Drive the card's chip select high so an inserted card stays off the screen's bus. */
void game_storage_sd_idle(void);
/* Upload page: keep the card mounted while open (true = card found). */
bool game_storage_card_hold(bool on);
bool game_storage_card_present(void);
/* true when the last card mount failed only for lack of internal RAM (a big game is loaded) */
bool game_storage_card_no_memory(void);
const char *game_storage_card_root(void);
/* ROM and save path for any game, internal or card (marker 1 = card root, 2 = card roms/). */
bool game_storage_paths(const game_entry_t *entry, char rom[GAME_PATH_BYTES], char save[GAME_PATH_BYTES]);
/* Erase the memory card (FAT32 + roms folder). ESP_ERR_NOT_FOUND = no card. */
esp_err_t game_storage_card_format(unsigned *size_gb_x10);
void game_storage_sd_test(unsigned khz);
/* Card size in MB once a format has started (0 before). */
unsigned game_storage_card_format_mb(void);
typedef struct {
    bool sticky_ok, card;
    uint64_t sticky_free, sticky_total, card_free, card_total;
} game_storage_space_t;
/* Free space; check_card mounts the card briefly, otherwise the card numbers
 * are from the last GAMES list. */
void game_storage_space(game_storage_space_t *out, bool check_card);
enum { COVER_W = 192, COVER_H = 192, COVER_BYTES = COVER_W * COVER_H / 8 };
bool game_storage_cover_path(const char *name, char *out, size_t n);
bool game_storage_cover_load(const game_entry_t *entry, uint8_t *bits, size_t size);
const char *game_storage_shot_dir(bool *on_card);
/* Leaving a game: copy its save from the Sticky to the card (ESP_ERR_NOT_FOUND = no card). */
esp_err_t game_storage_save_to_card(const game_entry_t *entry);
/* COPY TO CARD (runs long; poll game_storage_copy_progress from another task). */
esp_err_t game_storage_copy_to_card(unsigned *copied, unsigned *skipped, unsigned *failed);
void game_storage_copy_progress(unsigned *done, unsigned *total, char *name, size_t n);
void game_storage_card_release(void);
