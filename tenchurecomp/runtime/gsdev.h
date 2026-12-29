/* The GS renderer's device layer (NOTES.md "Vulkan back end", step 3).
 * gs_gl.c holds the GS logic (targets, page handoff, texture cache, read-backs,
 * Z sync, batching); everything it asks of the GPU goes through these calls.
 * gsdev_gl.c implements them on OpenGL 3.3; gsdev_vk.c will on Vulkan.
 *
 * Images (dtex) store GS row y at image row y, x at column x, at whatever
 * scale the caller made them (targets are FBW*64*S x 1024*S). Rectangles are
 * in image pixels unless a comment says GS pixels. */
#pragma once
#include "rt.h"
#include "gs.h"

typedef u32 dtex;   /* 0 = none */
enum { DF_RGBA8, DF_RGBA32F, DF_D32F };

dtex dev_tex_new(int w, int h, int fmt);        /* contents undefined */
void dev_tex_free(dtex t);
/* a sampled RGBA8 image with mip levels (a texture pack's picture: one image, one allocation) */
dtex dev_tex_new_mips(int w, int h, int levels);   /* 0 if any level cannot be made */
/* rows [y, y + rows) of a level w wide (rgba: its row y first); 0 if it could not be queued */
int dev_tex_upload_level(dtex t, int level, int w, int y, int rows, const u32 *rgba);
size_t dev_tex_need(int w, int h, int levels);   /* graphics memory such an image takes (0: not known, as on OpenGL) */
size_t dev_tex_retiring(void);  /* bytes of such images freed here but still held for earlier GPU work (OpenGL: 0, not known) */
void dev_tex_upload(dtex t, int x, int y, int w, int h, const u32 *rgba);   /* rows of w, top row = image row y */
void dev_clear_color(dtex t, float r, float g, float b, float a);           /* the whole image */
void dev_clear_depth(dtex c, dtex z, float v);                              /* c: the colour image it goes with */
/* w x h RGBA pixels into rectangle (dx, dy, dw, dh) of t (tw x th), nearest (each pixel becomes an S x S block) */
void dev_put_rgba(dtex t, int tw, int th, int dx, int dy, int dw, int dh, const u32 *pix, int w, int h);
/* a 1:1 copy of a rectangle (formats may differ: RGBA8 -> RGBA32F for the colour-wrap pass) */
void dev_copy_rect(dtex src, int sx, int sy, dtex dst, int dx, int dy, int w, int h);
/* read GS pixels (x, y, w, h) of a target made at scale s: exact = the top-left sub-pixel of each
   s x s block (the GS sample point), else the nearest-filter pick (the middle one). out: w*h RGBA */
void dev_read_down(dtex t, int s, int x, int y, int w, int h, int exact, u32 *out);
/* the same without waiting: into async slot k (0/1) of owner (an opaque id); map gives the pixels later */
void dev_read_down_async(dtex t, int s, int x, int y, int w, int h, void *owner, int k);
const u32 *dev_async_map(void *owner, int k);   /* NULL if nothing was captured */
void dev_async_unmap(void *owner, int k);
void dev_async_free(void *owner);
/* depth (0..1 floats) of image pixels (x, y, w, h) of z (attached with colour c): out w*h */
void dev_read_depth(dtex c, dtex z, int x, int y, int w, int h, float *out);

/* one GS batch */
typedef struct {
    float rtsize[2], half, yoff;
    int tme, fst, tfx, tcc, linear, rt24, aem;
    float tsize[2], tmap[4]; int wrap[2], region[4]; float ta0;
    int atst, aref, fge; float fogcol[3];
    int abe, csel, pabe, fba, abd[4], sgn[2]; float fix;
    int mxl, mmin, lcm, mipl; float mipk;
    int snap;                    /* 2D at 1x: the scale S, each S x S block takes its GS sample point's texel; 0 off */
} dev_uniforms;
typedef struct {
    dtex color, depth;           /* depth 0: no depth buffer */
    int vw, vh;                  /* viewport = the whole image */
    int scissor[4];              /* x, y, w, h in image pixels */
    int ztest;                   /* 0 off, else 1 + GS ZTST (NEVER, ALWAYS, GEQUAL, GREATER) */
    int zwrite;
    int cm[4];                   /* colour write mask r g b a */
    int blend;                   /* 0 off, 1 GS blend: (src*o_col) +- (dst*o_fac) */
    int blend_eq;                /* 0 add, 1 subtract (src - dst), 2 reverse subtract (dst - src) */
    int lines;                   /* 1 GL_LINES, else triangles */
    dtex tex[7];                 /* level 0 and mip levels 1..6 */
    dtex dst;                    /* a copy of the target for blends with destination alpha (ALPHA C = 1); 0: Ad taken as 0x80 (GL only so far) */
    /* alpha test passes: pass 0 draws what passes, pass 1 what fails with afail's masks */
    int pass0, pass1, afail;
    dev_uniforms u;
} dev_batch;
void dev_draw_batch(const dev_batch *b, const gs_vertex *v, u32 n);

/* the colour-wrap / FBMSK resolve: dst = (src mod 256 or clamped) & ~mask | old & mask, over the whole image of dst */
void dev_resolve(dtex dst, int vw, int vh, const int *scissor, const int *cm, dtex src, dtex old, int wrap, const u32 mask4[4]);   /* only inside scissor (x, y, w, h) */

/* present (still in gs_gl.c, OpenGL only): moves into the device with the Vulkan back end */
