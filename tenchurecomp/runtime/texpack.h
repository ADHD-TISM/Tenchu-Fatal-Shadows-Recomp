/* Texture dump and replacement packs (texpack.c). Called on the graphics thread (gs_gl.c). */
#include "gsdev.h"
typedef struct {
    int K;                  /* the replacement is K times the original in both axes (2, 4 or 8) */
    int levels;             /* mip levels of tex, the picture included */
    dtex tex;
} texrep;
int texpack_count(void);    /* pictures found in textures\pack */
int texpack_wanted(void);   /* a pack is there and switched on */
int texpack_active(void);   /* texture_dump or a pack: decoded textures need their hash */
u64 texpack_hash(const u32 *pix, u32 w, u32 h);
void texpack_dump(u64 hash, const u32 *pix, u32 w, u32 h);
/* the pack's picture for this texture, or NULL: none, not loaded yet, or not usable */
const texrep *texpack_get(u64 hash, u32 w, u32 h);
void texpack_frame(void);   /* once a present: keep the loaded pictures under texture_memory */
