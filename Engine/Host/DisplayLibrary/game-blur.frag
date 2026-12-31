// SPDX-License-Identifier: GPL-3.0-only
#version 440

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(std140, binding = 0) uniform Frame {
    mat4 matrix;
    float opacity;
    float progress;
} frame;

layout(binding = 1) uniform sampler2D gameImage;
layout(binding = 2) uniform sampler2D gaussianImage;

void main()
{
    if (frame.progress <= 0.0) {
        color = texture(gameImage, uv) * frame.opacity;
        return;
    }
    // Scanout images can carry an unused alpha channel. The game is the
    // opaque background of the menu. Only the transition needs both images.
    vec3 background = texture(gaussianImage, uv).rgb * 0.58;
    if (frame.progress < 1.0)
        background = mix(texture(gameImage, uv).rgb, background, frame.progress);
    color = vec4(background, 1.0) * frame.opacity;
}
