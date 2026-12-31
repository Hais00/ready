#version 450
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
layout(push_constant) uniform Frame { float shift; float red; } frame;
layout(location = 0) out vec4 paint;
void main()
{
    // 64x64 target. Edges never cross a pixel centre, so every result is exact.
    const vec2 at[3] = vec2[](vec2(8, 8), vec2(56, 8), vec2(32, 56));
    gl_Position = vec4((at[gl_VertexIndex] + vec2(frame.shift, 0)) / 32.0 - 1.0, 0, 1);
    paint = vec4(frame.red, 1, 0, 1);
}
