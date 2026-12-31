// SPDX-License-Identifier: GPL-3.0-only
#version 440

layout(location = 0) in vec2 position;
layout(location = 1) in vec2 texcoord;
layout(location = 0) out vec2 uv;

layout(std140, binding = 0) uniform Frame {
    mat4 matrix;
    float opacity;
    float extended;
    float wideSDR;
} frame;

void main()
{
    uv = texcoord;
    gl_Position = frame.matrix * vec4(position, 0.0, 1.0);
}
