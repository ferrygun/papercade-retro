#pragma once
#include <stdbool.h>
#include <stddef.h>

bool game_session_start(void);

bool game_session_ready(void);
const char *game_session_name(void);

bool game_session_select(void);
/* game_session_play() returns this when the player left the game idle (auto-sleep). */
#define GAME_SESSION_IDLE 4u
unsigned game_session_play(void);

bool game_session_ensure_saved(void);
void game_session_mem_mark(const char *where);   /* log free internal RAM */
/* Saves and closes the loaded game when internal RAM is short (before Wi-Fi). */
bool game_session_unload_if_short(size_t internal_needed);
void game_session_save_state(void);
bool game_session_load_checkpoint(void);

/* Sticky: friendly name for a game file ("Tetris (World).gb" -> "Tetris"). */
void game_session_display_name(const char *file, char *out, size_t size);
/* Sticky: drop the loaded game if its file was deleted (e.g. from the phone page). */
void game_session_forget_if_deleted(void);
#include <stdint.h>
/* WAKE INTO GAME: reload the last game (and checkpoint). True = ready to play. */
bool game_session_resume_last(void);
/* Sleep screen: last frame as a 320x288 1-bit picture (11520 bytes). */
bool game_session_sleep_picture(uint8_t *bits);
/* Pause menu SCREENSHOT: BMP to the card (or the Sticky). */
bool game_session_screenshot(bool *on_card, char *name_out, size_t name_len);
