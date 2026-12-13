#version 450
// a quad over the swapchain image (gs_vk.c draw_screen): the area-filtered picture and the in-game menu
layout(push_constant) uniform P { vec4 dst; vec4 src; } pc;   // dst: x0, y0, x1, y1 in NDC (y0 the top); src: u0, v0, u1, v1
layout(location=0) out vec2 v_uv;
void main() {
    vec2 c = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
    gl_Position = vec4(mix(pc.dst.xy, pc.dst.zw, c), 0.0, 1.0);
    v_uv = mix(pc.src.xy, pc.src.zw, c);
}
