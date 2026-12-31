// SPDX-License-Identifier: GPL-3.0-only
#version 450
layout(std430, binding = 0) readonly buffer Coverage { uint atlas[]; };
layout(location = 0) flat in vec4 tint;
layout(location = 1) flat in uvec2 typeOffset;
layout(location = 2) flat in vec3 dimensions;
layout(location = 3) in vec2 local;
layout(location = 0) out vec4 color;

void main() {
    float coverage;
    if (typeOffset.x == 1u) {
        uvec2 size = uvec2(dimensions.xy);
        uvec2 p = uvec2(clamp(floor(local), vec2(0), dimensions.xy - 1.0));
        uint index = 262144u + typeOffset.y + p.y * size.x + p.x;
        coverage = float((atlas[index >> 2u] >> ((index & 3u) * 8u)) & 255u) / 255.0;
    } else if (typeOffset.x == 2u) {
        vec2 d = vec2(local.x - clamp(local.x, 0.0, dimensions.x), local.y);
        coverage = clamp(dimensions.z + 0.5 - length(d), 0.0, 1.0);
    } else {
        vec2 halfSize = dimensions.xy * 0.5;
        vec2 d = abs(local - halfSize) - halfSize + dimensions.z;
        float distanceToEdge = length(max(d, vec2(0))) + min(max(d.x, d.y), 0.0) - dimensions.z;
        coverage = clamp(0.5 - distanceToEdge, 0.0, 1.0);
    }
    float alpha = tint.a * coverage;
    color = vec4(tint.rgb * alpha, alpha);
}
