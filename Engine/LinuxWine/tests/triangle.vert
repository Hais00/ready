// SPDX-License-Identifier: GPL-3.0-only
#version 450
const vec2 positions[3] = vec2[](vec2(-0.75, -0.75), vec2(0.75, -0.75), vec2(0.0, 0.75));
void main() {
    gl_Position = vec4(positions[gl_VertexIndex], 0, 1);
#ifdef READY_LOCAL_RENDER
    gl_Position.x += float(gl_InstanceIndex - 6) / 32.0;
#endif
}
