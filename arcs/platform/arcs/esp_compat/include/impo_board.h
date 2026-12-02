/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The shared Link only uses this description view. ARCS supplies its full
 * gadget_board_t command/event metadata via impo_commands_capabilities. */
typedef struct { const char *description; } impo_board_t;
extern const impo_board_t *impo_board;
bool impo_board_offers(const char *name);
#ifdef __cplusplus
}
#endif
