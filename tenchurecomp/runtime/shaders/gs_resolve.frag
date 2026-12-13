#version 450
// the colour-wrap / FBMSK resolve (gs_gl.c wfs_src): dst = (new mod 256 or clamped) & ~mask | old & mask
layout(push_constant) uniform PC { uvec4 mask; int wrap; } pc;
layout(set=0, binding=0) uniform sampler2D u_tex;
layout(set=0, binding=1) uniform sampler2D u_old;
layout(location=0) out vec4 o;
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  vec4 v = floor(texelFetch(u_tex, p, 0) * 255.0 + 0.5);
  v = pc.wrap == 1 ? mod(v, 256.0) : clamp(v, 0.0, 255.0);
  uvec4 n = uvec4(v), d = uvec4(floor(texelFetch(u_old, p, 0) * 255.0 + 0.5));
  o = vec4((n & ~pc.mask) | (d & pc.mask)) / 255.0;
}
