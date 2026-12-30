#pragma once
#include <stdint.h>
#include <stdbool.h>
/* Back gestures replace navigation rows while preserving action indices. */
#define MENU_BACK "\033BACK"
#define MENU_CANCEL "\033CANCEL"

/* Returned by menu_choose when an idle timeout is set and nothing happened. */
#define MENU_IDLE (-3)
void menu_set_idle_timeout(int64_t us);

int menu_choose(const char *title, const char *subtitle, const char *const *items,
                unsigned count, unsigned *selected, int *direction);
void menu_notice(const char *title, const char *line1, const char *line2);
bool menu_confirm(const char *title, const char *question, const char *action);
/* Sticky: two-choice confirm with custom labels; true = second (action) chosen. */
bool menu_confirm_labels(const char *title, const char *question, const char *keep, const char *action);
