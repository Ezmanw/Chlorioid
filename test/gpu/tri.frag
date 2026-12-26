#version 450
layout(location = 0) in vec2 p;
layout(location = 0) out vec4 c;
void main() { ivec2 q = ivec2(gl_FragCoord.xy); if (((q.x ^ q.y) & 16) != 0) discard; c = vec4(vec2(q & 255) / 255.0, 1.0, 1.0); }
