#version 450
// the colour-wrap / FBMSK resolve (gs_gl.c wfs_src): dst = (new mod 256 or clamped) & ~mask | old & mask
// wrap & 3 == 2: Tenchu's depth fog (gs_gl.c depth_to_colour): u_tex is the depth buffer, the new bits come from it
layout(push_constant) uniform PC { uvec4 mask; int wrap; } pc;
layout(set=0, binding=0) uniform sampler2D u_tex;
layout(set=0, binding=1) uniform sampler2D u_old;
layout(location=0) out vec4 o;
uvec4 z2a(float dz, int f, uvec4 m) {
  float zf = dz * 4294967296.0;
  uint z = dz <= 0.0 ? 0u : dz >= 1.0 ? 0xffffffffu : zf < 8388608.0 ? uint(zf + 0.5) : uint(zf);
  uint W = ~(m.r | (m.g << 8) | (m.b << 16) | (m.a << 24)), w16 = (W >> 16) | (W & 0xffffu), r = 0u;
  uint ta0 = uint(f >> 8) & 255u, ta1 = uint(f >> 16) & 255u;
  for (int hf = 0; hf < 2; hf++) {
    uint h = (z >> uint(16 * ((f & 4) != 0 ? hf ^ 1 : hf))) & 0xffffu;
    uint a8 = ((f & 8) != 0 && (h & 0x7fffu) == 0u) ? 0u : (h & 0x8000u) != 0u ? ta1 : ta0;
    if ((f & 16) != 0) a8 |= 0x80u;
    r |= (((h & 0x7fffu) | ((a8 & 0x80u) != 0u ? 0x8000u : 0u)) & w16) << uint(16 * hf);
  }
  r &= W;
  return uvec4(r & 255u, (r >> 8) & 255u, (r >> 16) & 255u, r >> 24);
}
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  vec4 v = floor(texelFetch(u_tex, p, 0) * 255.0 + 0.5);
  v = pc.wrap == 1 ? mod(v, 256.0) : clamp(v, 0.0, 255.0);
  uvec4 n = (pc.wrap & 3) == 2 ? z2a(texelFetch(u_tex, p, 0).r, pc.wrap, pc.mask) : uvec4(v);
  uvec4 d = uvec4(floor(texelFetch(u_old, p, 0) * 255.0 + 0.5));
  o = vec4((n & ~pc.mask) | (d & pc.mask)) / 255.0;
}
