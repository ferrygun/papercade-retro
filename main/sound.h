#pragma once
#include <stdbool.h>
/* Short beeps on the Sticky's buzzer (GPIO48). Non-blocking; does nothing when off. */
typedef enum { SOUND_MOVE, SOUND_SELECT, SOUND_BACK, SOUND_SHUTTER, SOUND_ON, SOUND_OFF, SOUND_WARN } sound_t;
void sound_init(void);
void sound_set_enabled(bool on);
void sound_play(sound_t s);
/* 0 off, 1 low, 2 medium, 3 high. */
void sound_set_level(unsigned level);
