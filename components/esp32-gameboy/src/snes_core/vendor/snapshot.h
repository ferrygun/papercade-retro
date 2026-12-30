#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

bool S9xSaveState(const char *filename);
bool S9xLoadState(const char *filename);
/* Sticky Boy: snapshot to / from memory. */
size_t S9xStateSize(void);
bool S9xSaveStateMem(uint8_t *dst);
bool S9xLoadStateMem(const uint8_t *src);
/* Blocks of the snapshot (block 0 is the 16-byte header). For loading, call
 * S9xLoadStateBegin, fill the blocks it lists, then S9xLoadStateFinish. */
#define S9X_STATE_SECTIONS 13
int S9xStateSections(uint8_t **ptr, size_t *len);
void S9xLoadStateBegin(void);
void S9xLoadStateFinish(void);
