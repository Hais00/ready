#version 450
// Ready monitor output: the game's sRGB image mapped to the monitor's panel
// primaries (from its EDID), in linear light. flags.x: source holds sRGB-
// encoded values in a UNORM format (decode here); flags.y: target is UNORM
// (encode here); sRGB formats are decoded/encoded by the hardware.
layout(set = 0, binding = 0) uniform sampler2D source;
layout(push_constant) uniform Params { vec4 row0; vec4 row1; vec4 row2; vec4 flags; } params;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
vec3 decode(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }
vec3 encode(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c)); }
void main()
{
    vec4 s = texture(source, uv);
    vec3 linear = params.flags.x > 0.5 ? decode(s.rgb) : s.rgb;
    vec3 mapped = clamp(vec3(dot(params.row0.xyz, linear), dot(params.row1.xyz, linear), dot(params.row2.xyz, linear)), 0.0, 1.0);
    color = vec4(params.flags.y > 0.5 ? encode(mapped) : mapped, 1.0);
}
