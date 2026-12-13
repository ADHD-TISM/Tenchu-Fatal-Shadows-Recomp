#version 450
// FSR 1, pass 1 (EASU): the picture, upscaled into an image of exactly its size on screen. AMD's code in ../fsr.
#extension GL_GOOGLE_include_directive : require
#ifdef GL_TARGET
uniform sampler2D u_tex; uniform vec4 u_src; in vec2 v_uv; out vec4 o;
#define SRC u_src
#else
layout(set=0, binding=0) uniform sampler2D u_tex;
layout(push_constant) uniform P { vec4 dst; vec4 src; } pc;   // as quad.vert
#define SRC pc.src
layout(location=0) in vec2 v_uv;
layout(location=0) out vec4 o;
#endif
#define A_GPU 1
#define A_GLSL 1
#include "../fsr/ffx_a.h"
#define FSR_EASU_F 1
// the taps stay in the picture's rectangle: around it the GS target holds other things
vec2 inside(vec2 p) {
  vec2 one = 1.0 / vec2(textureSize(u_tex, 0));
  return clamp(p, SRC.xy + one, SRC.zw - one);
}
AF4 FsrEasuRF(AF2 p) { return textureGather(u_tex, inside(p), 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(u_tex, inside(p), 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(u_tex, inside(p), 2); }
#include "../fsr/ffx_fsr1.h"
void main() {
  vec2 ts = vec2(textureSize(u_tex, 0));
  vec2 step_ = vec2(dFdx(v_uv.x), dFdy(v_uv.y)) * ts;     // source pixels per output pixel
  uvec2 ip = uvec2(gl_FragCoord.xy);                      // the image is the picture: its origin is (0, 0)
  vec2 origin = v_uv * ts - (vec2(ip) + 0.5) * step_;     // the picture's corner in the source
  AU4 c0, c1, c2, c3;
  FsrEasuConOffset(c0, c1, c2, c3, step_.x, step_.y, ts.x, ts.y, 1.0, 1.0, origin.x, origin.y);
  AF3 c;
  FsrEasuF(c, ip, c0, c1, c2, c3);
  o = vec4(c, 1.0);
}
