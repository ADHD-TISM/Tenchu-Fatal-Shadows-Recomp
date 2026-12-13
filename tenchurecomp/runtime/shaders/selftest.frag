#version 450
// gs_vk.c self-test: the colour from the push constants
layout(push_constant) uniform P { vec4 col; } pc;
layout(location = 0) out vec4 o;
void main() { o = pc.col; }
