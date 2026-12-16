/* PCSX2-compatible HD texture replacement (replacements/ folder). */
#pragma once
#include "gs.h"
#include "gsdev.h"

void texrep_init(void);
void texrep_shutdown(void);
int texrep_active(void);

/* Hash GS texture state `s` and return a 1-based replacement ID, or 0 if none. */
u32 texrep_lookup(const gs_draw_state *s);

/* Return a GPU texture handle for a 1-based replacement ID (cached in texrep's
 * GPU LRU cache; caller must NOT free it). Returns 0 on load failure. */
dtex texrep_acquire(u32 rep_id);
