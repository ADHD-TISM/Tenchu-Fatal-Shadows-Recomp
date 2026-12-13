#version 450
// the menu bitmap, linear filter; blended with its alpha (the pipeline), window alpha left opaque
layout(set=0, binding=0) uniform sampler2D u_menu;
layout(location=0) in vec2 v_uv;
layout(location=0) out vec4 o;
void main() { o = texture(u_menu, v_uv); }
