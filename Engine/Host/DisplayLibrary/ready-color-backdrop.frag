// SPDX-License-Identifier: GPL-3.0-only
#version 440
layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;
layout(std140, binding = 0) uniform Params {
    mat4 qt_Matrix;
    float qt_Opacity;
    float time;
    vec2 extent;
    vec4 mood;
} u;

float glow(float distance, float width)
{
    float radius = distance / width;
    return exp(-radius * radius);
}

vec3 ribbon(float distance, float width)
{
    return glow(distance, width * 0.64) * vec3(1.18, 1.10, 1.20)
         + glow(distance + width * 0.44, width * 0.67) * vec3(0.56, 0.09, 0.66)
         + glow(distance - width * 0.88, width * 0.96) * vec3(0.025, 0.22, 0.59)
         + glow(distance - width * 0.92, width * 2.35) * vec3(0.12, 0.025, 0.27);
}

vec3 backdrop(vec2 uv, float phase)
{
    float sway = sin(phase * 0.18);
    float breathe = sin(phase * 0.26);
    vec2 p = uv + vec2(0.022 * sway, 0.027 * breathe);
    vec2 q = p + vec2(0.058, -0.642);
    vec2 arc = vec2(0.953 * q.x + 0.304 * q.y, -0.304 * q.x + 0.953 * q.y);
    float distance = length(arc / vec2(0.235, 0.375)) - 1.0;
    vec3 left = ribbon(distance, 0.279) * (0.63 + 0.43 * glow(p.y - 0.63, 0.44));

    float topDistance = p.x - (0.57 + (0.2 - p.y) * 0.51 + 0.8 * (p.y - 0.15) * (p.y - 0.15));
    vec3 top = ribbon(topDistance, 0.04) * (1.13 * glow(p.y + 0.005, 0.192));
    float lowDistance = p.x - (0.512 + (0.83 - p.y) * 0.59 + 0.47 * (p.y - 0.95) * (p.y - 0.95));
    vec3 low = ribbon(lowDistance, 0.049) * (0.99 * glow(p.y - 1.11, 0.36));

    float slopeDistance = p.y - (0.425 - 0.67 * (p.x - 0.72) + 0.045 * sin(p.x * 5.0));
    vec3 crest = glow(slopeDistance - 0.015, 0.028) * glow(p.x - 1.0, 0.38) * vec3(0.073, 0.207, 0.375)
               + glow(slopeDistance + 0.016, 0.02) * glow(p.x - 0.87, 0.26) * vec3(0.178, 0.026, 0.106);
    vec3 wash = glow(p.y - 0.05, 0.37) * glow(p.x - 0.05, 0.3) * vec3(0.085, 0.025, 0.19)
              + glow(p.x - 0.625, 0.203) * glow(p.y - 0.936, 0.32) * vec3(0.24, 0.099, 0.46);
    return vec3(0.012, 0.007, 0.024) + left + top + low + crest + wash;
}

vec3 moodHue(vec3 color, float angle)
{
    const vec3 axis = vec3(0.57735027);
    return color * cos(angle) + cross(axis, color) * sin(angle) + axis * dot(axis, color) * (1.0 - cos(angle));
}

void main()
{
    vec2 pixel = floor(qt_TexCoord0 * u.extent);
    float dither = fract(dot(pixel, vec2(0.75487766, 0.56984029))) - 0.5;
    vec2 uv = vec2(qt_TexCoord0.y, 1.0 - qt_TexCoord0.x); // a quarter turn
    vec3 color = moodHue(backdrop(uv, u.time), 0.75 * u.mood.x) * (1.0 + 0.12 * u.mood.y);
    color = clamp(color + dither / 255.0, 0.0, 1.0);
    fragColor = vec4(color, 1.0) * u.qt_Opacity;
}
