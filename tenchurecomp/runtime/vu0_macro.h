/* VU0 macro mode (COP2 ops in EE code), inlined at each call site. The
 * generated code passes a constant instruction word, so clang folds the
 * decode, the dest masks and the register numbers away. Results equal
 * vu0_macro_ref (vu0.c) bit for bit: the SSE lanes do the same IEEE single
 * ops as its scalar code (checked with a random-state harness, NOTES
 * "VU0 macro ops inline"). Ops not handled here call vu0_macro_ref. */
#pragma once
#include <emmintrin.h>

void vu0_macro_ref(u32 w);

#define V0AI static inline __attribute__((always_inline))
V0AI __m128i v0_i4(u32 x) { return _mm_set1_epi32((int)x); }
/* PS2 clamp, as fpu_fix per lane: inf/nan -> +-max, exponent 0 -> signed 0 */
V0AI __m128 v0_fix(__m128 x) {
    __m128i b = _mm_castps_si128(x), e = _mm_and_si128(b, v0_i4(0x7f800000u)), sg = _mm_and_si128(b, v0_i4(0x80000000u));
    __m128i inf = _mm_cmpeq_epi32(e, v0_i4(0x7f800000u)), m = _mm_or_si128(inf, _mm_cmpeq_epi32(e, _mm_setzero_si128()));
    __m128i r = _mm_or_si128(_mm_andnot_si128(m, b), _mm_and_si128(m, sg));
    return _mm_castsi128_ps(_mm_or_si128(r, _mm_and_si128(inf, v0_i4(0x7f7fffffu))));
}
V0AI __m128 v0_src(int n) { return n ? v0_fix(_mm_loadu_ps(ee.vf[n].f)) : _mm_setr_ps(0, 0, 0, 1); }
V0AI __m128 v0_mask(int dest) {
    return _mm_castsi128_ps(_mm_setr_epi32(dest & 8 ? -1 : 0, dest & 4 ? -1 : 0, dest & 2 ? -1 : 0, dest & 1 ? -1 : 0));
}
V0AI __m128 v0_bc(__m128 t, int bc) {
    switch (bc) {
    case 0: return _mm_shuffle_ps(t, t, 0x00);
    case 1: return _mm_shuffle_ps(t, t, 0x55);
    case 2: return _mm_shuffle_ps(t, t, 0xaa);
    default: return _mm_shuffle_ps(t, t, 0xff);
    }
}
/* MAC (vi17) and status (vi16) of a clamped result r, as set_flags in vu0.c */
V0AI void v0_flags(int dest, __m128 r) {
    static const u8 rev[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };   /* lane c -> bit 3-c */
    __m128i b = _mm_castps_si128(r);
    int z = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(b, v0_i4(0x7f800000u)), _mm_setzero_si128())));
    int s = _mm_movemask_ps(r);
    u32 mac = (rev[z] & dest) | ((rev[s] & dest) << 4);
    u32 st = ee.vi[16] & ~3u;
    if (mac & 0x0f) st |= 1 | 0x40;
    if (mac & 0xf0) st |= 2 | 0x80;
    ee.vi[17] = mac; ee.vi[16] = st;
}
V0AI void v0_put(vf128 *d, int dest, __m128 r) {
    __m128 m = v0_mask(dest);
    if (dest == 15) _mm_storeu_ps(d->f, r);
    else _mm_storeu_ps(d->f, _mm_or_ps(_mm_andnot_ps(m, _mm_loadu_ps(d->f)), _mm_and_ps(m, r)));
}
V0AI void v0_wr(int fd, int dest, __m128 r) { r = v0_fix(r); v0_flags(dest, r); if (fd) v0_put(&ee.vf[fd], dest, r); }
V0AI void v0_wrn(int fd, int dest, __m128 r) { if (fd) v0_put(&ee.vf[fd], dest, v0_fix(r)); }   /* MAX/MINI: no flags */
V0AI void v0_wracc(int dest, __m128 r) { r = v0_fix(r); v0_flags(dest, r); v0_put(&ee.vacc, dest, r); }
V0AI __m128 v0_madd(__m128 a, __m128 s, __m128 t) { return _mm_add_ps(a, v0_fix(_mm_mul_ps(s, t))); }
V0AI __m128 v0_msub(__m128 a, __m128 s, __m128 t) { return _mm_sub_ps(a, v0_fix(_mm_mul_ps(s, t))); }
#define V0_YZX(v) _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1))
#define V0_ZXY(v) _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 0, 2))

V0AI void vu0_macro(u32 w) {
    int dest = (w >> 21) & 15, ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31, fn = w & 63, bc = w & 3;
    __m128 S = v0_src(fs), T = v0_src(ft), A = _mm_loadu_ps(ee.vacc.f);
    __m128 tb = v0_bc(T, bc), q = _mm_set1_ps(ee.vq.f), I = _mm_set1_ps(ee.vi_reg.f);
    if (fn < 0x3c) {
        switch (fn) {
        case 0x00: case 0x01: case 0x02: case 0x03: v0_wr(fd, dest, _mm_add_ps(S, tb)); return;
        case 0x04: case 0x05: case 0x06: case 0x07: v0_wr(fd, dest, _mm_sub_ps(S, tb)); return;
        case 0x08: case 0x09: case 0x0a: case 0x0b: v0_wr(fd, dest, v0_madd(A, S, tb)); return;
        case 0x0c: case 0x0d: case 0x0e: case 0x0f: v0_wr(fd, dest, v0_msub(A, S, tb)); return;
        case 0x10: case 0x11: case 0x12: case 0x13: v0_wrn(fd, dest, _mm_max_ps(S, tb)); return;
        case 0x14: case 0x15: case 0x16: case 0x17: v0_wrn(fd, dest, _mm_min_ps(S, tb)); return;
        case 0x18: case 0x19: case 0x1a: case 0x1b: v0_wr(fd, dest, _mm_mul_ps(S, tb)); return;
        case 0x1c: v0_wr(fd, dest, _mm_mul_ps(S, q)); return;
        case 0x1d: v0_wrn(fd, dest, _mm_max_ps(S, I)); return;
        case 0x1e: v0_wr(fd, dest, _mm_mul_ps(S, I)); return;
        case 0x1f: v0_wrn(fd, dest, _mm_min_ps(S, I)); return;
        case 0x20: v0_wr(fd, dest, _mm_add_ps(S, q)); return;
        case 0x21: v0_wr(fd, dest, v0_madd(A, S, q)); return;
        case 0x22: v0_wr(fd, dest, _mm_add_ps(S, I)); return;
        case 0x23: v0_wr(fd, dest, v0_madd(A, S, I)); return;
        case 0x24: v0_wr(fd, dest, _mm_sub_ps(S, q)); return;
        case 0x25: v0_wr(fd, dest, v0_msub(A, S, q)); return;
        case 0x26: v0_wr(fd, dest, _mm_sub_ps(S, I)); return;
        case 0x27: v0_wr(fd, dest, v0_msub(A, S, I)); return;
        case 0x28: v0_wr(fd, dest, _mm_add_ps(S, T)); return;
        case 0x29: v0_wr(fd, dest, v0_madd(A, S, T)); return;
        case 0x2a: v0_wr(fd, dest, _mm_mul_ps(S, T)); return;
        case 0x2b: v0_wrn(fd, dest, _mm_max_ps(S, T)); return;
        case 0x2c: v0_wr(fd, dest, _mm_sub_ps(S, T)); return;
        case 0x2d: v0_wr(fd, dest, v0_msub(A, S, T)); return;
        case 0x2e: v0_wr(fd, 14, v0_msub(A, V0_YZX(S), V0_ZXY(T))); return;   /* VOPMSUB */
        case 0x2f: v0_wrn(fd, dest, _mm_min_ps(S, T)); return;
        }
        vu0_macro_ref(w); return;   /* integer ops, VCALLMS(R), unknown */
    }
    int op = ((w >> 4) & 0x7c) | bc, c;
    float Sa[4], Ta[4]; _mm_storeu_ps(Sa, S); _mm_storeu_ps(Ta, T);
    switch (op) {
    case 0x00: case 0x01: case 0x02: case 0x03: v0_wracc(dest, _mm_add_ps(S, tb)); return;
    case 0x04: case 0x05: case 0x06: case 0x07: v0_wracc(dest, _mm_sub_ps(S, tb)); return;
    case 0x08: case 0x09: case 0x0a: case 0x0b: v0_wracc(dest, v0_madd(A, S, tb)); return;
    case 0x0c: case 0x0d: case 0x0e: case 0x0f: v0_wracc(dest, v0_msub(A, S, tb)); return;
    case 0x10: case 0x11: case 0x12: case 0x13: {   /* VITOF0/4/12/15 */
        static const float sc[4] = { 1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768 };
        if (ft) for (c = 0; c < 4; c++) if ((dest >> (3 - c)) & 1) ee.vf[ft].f[c] = (float)ee.vf[fs].s[c] * sc[op & 3];
        return; }
    case 0x14: case 0x15: case 0x16: case 0x17: {   /* VFTOI0/4/12/15 */
        static const float sc[4] = { 1.0f, 16.0f, 4096.0f, 32768.0f };
        if (ft) for (c = 0; c < 4; c++) if ((dest >> (3 - c)) & 1) {
            float v = Sa[c] * sc[op & 3];
            ee.vf[ft].s[c] = v >= 2147483647.0f ? 0x7fffffff : v <= -2147483648.0f ? (s32)0x80000000 : (s32)v;
        }
        return; }
    case 0x18: case 0x19: case 0x1a: case 0x1b: v0_wracc(dest, _mm_mul_ps(S, tb)); return;
    case 0x1c: v0_wracc(dest, _mm_mul_ps(S, q)); return;
    case 0x1d: if (ft) for (c = 0; c < 4; c++) if ((dest >> (3 - c)) & 1) ee.vf[ft].f[c] = fabsf(Sa[c]); return;
    case 0x1e: v0_wracc(dest, _mm_mul_ps(S, I)); return;
    case 0x1f: {   /* VCLIPw.xyz fs, ft */
        float wv = fabsf(Ta[3]); u32 f = 0;
        if (Sa[0] > wv) f |= 1; if (Sa[0] < -wv) f |= 2;
        if (Sa[1] > wv) f |= 4; if (Sa[1] < -wv) f |= 8;
        if (Sa[2] > wv) f |= 16; if (Sa[2] < -wv) f |= 32;
        ee.vi[18] = ((ee.vi[18] << 6) | f) & 0xffffff;
        return; }
    case 0x20: v0_wracc(dest, _mm_add_ps(S, q)); return;
    case 0x21: v0_wracc(dest, v0_madd(A, S, q)); return;
    case 0x22: v0_wracc(dest, _mm_add_ps(S, I)); return;
    case 0x23: v0_wracc(dest, v0_madd(A, S, I)); return;
    case 0x24: v0_wracc(dest, _mm_sub_ps(S, q)); return;
    case 0x25: v0_wracc(dest, v0_msub(A, S, q)); return;
    case 0x26: v0_wracc(dest, _mm_sub_ps(S, I)); return;
    case 0x27: v0_wracc(dest, v0_msub(A, S, I)); return;
    case 0x28: v0_wracc(dest, _mm_add_ps(S, T)); return;
    case 0x29: v0_wracc(dest, v0_madd(A, S, T)); return;
    case 0x2a: v0_wracc(dest, _mm_mul_ps(S, T)); return;
    case 0x2c: v0_wracc(dest, _mm_sub_ps(S, T)); return;
    case 0x2d: v0_wracc(dest, v0_msub(A, S, T)); return;
    case 0x2e: v0_wracc(14, _mm_mul_ps(V0_YZX(S), V0_ZXY(T))); return;   /* VOPMULA */
    case 0x2f: return;   /* VNOP */
    case 0x30: if (ft) v0_put(&ee.vf[ft], dest, _mm_loadu_ps(ee.vf[fs].f)); return;   /* VMOVE (raw bits) */
    case 0x38: { int fsf = (w >> 21) & 3, ftf = (w >> 23) & 3; float d = Ta[ftf];   /* VDIV */
        ee.vq.f = d == 0.0f ? (((ee.vf[fs].u[fsf] ^ ee.vf[ft].u[ftf]) & 0x80000000u) ? -3.402823466e38f : 3.402823466e38f) : fpu_fix(Sa[fsf] / d); return; }
    case 0x39: { int ftf = (w >> 23) & 3; ee.vq.f = fpu_fix(sqrtf(fabsf(Ta[ftf]))); return; }   /* VSQRT */
    case 0x3a: { int fsf = (w >> 21) & 3, ftf = (w >> 23) & 3; float d = sqrtf(fabsf(Ta[ftf]));   /* VRSQRT */
        ee.vq.f = d == 0.0f ? 3.402823466e38f : fpu_fix(Sa[fsf] / d); return; }
    case 0x3b: return;   /* VWAITQ */
    }
    vu0_macro_ref(w);   /* MR32, LQI/SQI/LQD/SQD, MTIR/MFIR, ILWR/ISWR, random */
}
