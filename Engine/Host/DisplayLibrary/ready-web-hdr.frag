// SPDX-License-Identifier: GPL-3.0-only
#version 440

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(std140, binding = 0) uniform Frame {
    mat4 matrix;
    float opacity;
    float extended;
    float wideSDR;
} frame;
layout(binding = 1) uniform sampler2D page;

// ST 2084 EOTF. Ready maps diffuse white to 203 cd/m² and caps at 1000.
vec3 linear2020(vec3 pq)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    vec3 n = pow(pq, vec3(1.0 / m2));
    vec3 relative = pow(max(n - c1, vec3(0.0)) / (c2 - c3 * n), vec3(1.0 / m1));
    return min(relative * (10000.0 / 203.0), vec3(1000.0 / 203.0));
}

vec3 signedSRGB(vec3 linearRGB)
{
    vec3 x = abs(linearRGB);
    vec3 encoded = mix(1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055, 12.92 * x,
                       lessThanEqual(x, vec3(0.0031308)));
    return sign(linearRGB) * encoded;
}

void main()
{
    // QRhi RGB10A2 samples in RGBA order. Alpha in the page is unused.
    vec3 encoded = texture(page, uv).rgb;
    vec3 rgb = frame.wideSDR > 0.5
        ? mix(pow((encoded + 0.055) / 1.055, vec3(2.4)), encoded / 12.92, lessThanEqual(encoded, vec3(0.04045)))
        : linear2020(encoded);
    // Linear BT.2020 to linear BT.709, both D65. Preserve negative channels
    // and highlights on the float target for the final conversion to PQ.
    rgb = mat3( 1.660491, -0.124550, -0.018151,
               -0.587641,  1.132900, -0.100579,
               -0.072850, -0.008350,  1.118730) * rgb;
    if (frame.extended < 0.5 && frame.wideSDR < 0.5) {
        // A common gain keeps hue stable as highlights approach SDR white.
        float peak = max(rgb.r, max(rgb.g, rgb.b));
        const float knee = 0.8;
        if (peak > knee)
            rgb *= (1.0 - (1.0 - knee) * exp(-(peak - knee) / (1.0 - knee))) / peak;
        rgb = clamp(rgb, vec3(0.0), vec3(1.0));
    }
    color = vec4(signedSRGB(rgb), 1.0) * frame.opacity;
}
