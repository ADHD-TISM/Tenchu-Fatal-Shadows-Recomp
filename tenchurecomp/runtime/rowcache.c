/* Row cache for the lens-flare pixel query (main.c ee_hook 0x1618e0, gs.c gs_rowread).
 * The GS stage stores each 32x1 row it read; the EE answers the game's query from
 * the last stored row of the same source buffer and position, or, when the sun has
 * moved to a row not read yet, from the nearest stored row of that buffer within
 * 8 lines and 64 pixels (a visibility test one frame late from a neighbour: the
 * alternative is two full GS drains). */
#include "rt.h"
#include <windows.h>
#include <string.h>
#include <stdlib.h>

typedef struct { u32 bitblt, x0, y; int valid; u64 seq; u32 row[32]; } rowc_t;
static rowc_t rowc[16]; static int rowc_next;
static SRWLOCK rowc_lock = SRWLOCK_INIT;

/* seq: the order the reads were queued in (gs.c); async reads can land out of
   order, so an older read never replaces a newer one (Codex) */
void rowcache_put(u32 bitblt, u32 x0, u32 y, const u32 *row, u64 seq) {   /* GS stage */
    AcquireSRWLockExclusive(&rowc_lock);
    rowc_t *e = 0;
    for (int i = 0; i < 16; i++) if (rowc[i].valid && rowc[i].bitblt == bitblt && rowc[i].x0 == x0 && rowc[i].y == y) e = &rowc[i];
    if (e && e->seq > seq) { ReleaseSRWLockExclusive(&rowc_lock); return; }
    if (!e) { e = &rowc[rowc_next]; rowc_next = (rowc_next + 1) & 15; e->bitblt = bitblt; e->x0 = x0; e->y = y; }
    memcpy(e->row, row, sizeof e->row); e->valid = 1; e->seq = seq;
    ReleaseSRWLockExclusive(&rowc_lock);
}
/* 2: the same row; 1: a neighbour (out = the row read nearest to x, shifted so that
   out[x & 31] is its pixel nearest to x); 0: none */
int gs_rowcache_get(u32 bitblt, u32 x0, u32 y, u32 out[32]) {   /* EE */
    int got = 0, best = -1, bd = 1 << 30;
    AcquireSRWLockShared(&rowc_lock);
    for (int i = 0; i < 16; i++) {
        const rowc_t *e = &rowc[i];
        if (!e->valid || e->bitblt != bitblt) continue;
        if (e->x0 == x0 && e->y == y) { memcpy(out, e->row, 32 * 4); got = 2; break; }
        int dx = abs((int)e->x0 - (int)x0), dy = abs((int)e->y - (int)y);
        if (dx <= 64 && dy <= 8 && dx + 8 * dy < bd) { bd = dx + 8 * dy; best = i; }
    }
    if (!got && best >= 0) {
        const rowc_t *e = &rowc[best];
        for (int k = 0; k < 32; k++) {                       /* pixel x0+k, clamped into the row read */
            int sx = (int)x0 + k - (int)e->x0; if (sx < 0) sx = 0; if (sx > 31) sx = 31;
            out[k] = e->row[sx];
        }
        got = 1;
    }
    ReleaseSRWLockShared(&rowc_lock);
    return got;
}
void gs_rowcache_clear(void) { AcquireSRWLockExclusive(&rowc_lock); memset(rowc, 0, sizeof rowc); ReleaseSRWLockExclusive(&rowc_lock); }
