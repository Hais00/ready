// SPDX-License-Identifier: GPL-3.0-only
#version 450

layout(std430, binding = 0) readonly buffer LayerPixels {
    uint bgra[];
} pixels;

layout(push_constant) uniform Layer {
    ivec2 origin;
    uint width;
    uint firstPixel;
} layer;

layout(location = 0) out vec4 color;

void main()
{
    uvec2 pixel = uvec2(ivec2(gl_FragCoord.xy) - layer.origin);
    uint index = layer.firstPixel + pixel.y * layer.width + pixel.x;
    color = unpackUnorm4x8(pixels.bgra[index]).bgra;
}
