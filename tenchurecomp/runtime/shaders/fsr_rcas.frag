#version 450
// FSR 1, pass 2 (RCAS): sharpens the upscaled image as it is drawn to the window. AMD's code in ../fsr.
#extension GL_GOOGLE_include_directive : require
#ifdef GL_TARGET
uniform sampler2D u_tex; in vec2 v_uv; out vec4 o;
#else
layout(set=0, binding=0) uniform sampler2D u_tex;
layout(location=0) in vec2 v_uv;
layout(location=0) out vec4 o;
#endif
#define A_GPU 1
#define A_GLSL 1
#include "../fsr/ffx_a.h"
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(u_tex, clamp(p, ivec2(0), textureSize(u_tex, 0) - 1), 0); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "../fsr/ffx_fsr1.h"
void main() {
  AU4 con;
  FsrRcasCon(con, 0.2);   // AMD's default: 0 is sharpest, each 1.0 halves it
  AF3 c;
  FsrRcasF(c.r, c.g, c.b, uvec2(v_uv * vec2(textureSize(u_tex, 0))), con);
  o = vec4(c, 1.0);
}
