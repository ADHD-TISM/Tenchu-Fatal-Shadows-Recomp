#version 450
// the Sharp bilinear present filter, as gs_gl.c sfs_src: each source texel keeps a flat centre and blends with its
// neighbour only across one window pixel; where the picture is shrunk past 1.5x it averages, as the Smooth filter does
layout(set=0, binding=0) uniform sampler2D u_tex;
layout(location=0) in vec2 v_uv;
layout(location=0) out vec4 o;
void main() {
  vec2 ts = vec2(textureSize(u_tex, 0));
  vec2 fp = max(abs(vec2(dFdx(v_uv.x), dFdy(v_uv.y))), abs(vec2(dFdy(v_uv.x), dFdx(v_uv.y)))) * ts;
  if (max(fp.x, fp.y) > 1.5) {
    ivec2 n = ivec2(clamp(ceil(fp / 2.0), vec2(1.0), vec2(8.0)));
    vec2 st = fp / ts / vec2(n);
    vec2 base = v_uv - 0.5 * fp / ts + 0.5 * st;
    if (n == ivec2(1)) base = v_uv;
    vec3 acc = vec3(0.0);
    for (int y = 0; y < n.y; y++) for (int x = 0; x < n.x; x++) acc += textureLod(u_tex, base + st * vec2(x, y), 0.0).rgb;
    o = vec4(acc / float(n.x * n.y), 1.0);
    return;
  }
  vec2 scale = max(floor(1.0 / max(fp, vec2(1e-6)) + 0.01), vec2(1.0));
  vec2 t = v_uv * ts, flat_half = 0.5 - 0.5 / scale, d = fract(t) - 0.5;
  vec2 f = (d - clamp(d, -flat_half, flat_half)) * scale + 0.5;
  o = vec4(texture(u_tex, (floor(t) + f) / ts).rgb, 1.0);
}
