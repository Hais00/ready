// SPDX-License-Identifier: GPL-3.0-only
#version 450
layout(constant_id = 0) const bool linearize = false;
struct Item { vec4 rect; uint color; uint kind; uint offset; float param; };
layout(std430, binding = 0) readonly buffer Items { Item items[]; };
layout(push_constant) uniform View { vec2 extent; vec2 origin; } view;
layout(location = 0) flat out vec4 tint;
layout(location = 1) flat out uvec2 typeOffset;
layout(location = 2) flat out vec3 dimensions;
layout(location = 3) out vec2 local;

void main() {
    const vec2 quad[6] = vec2[](vec2(0,0), vec2(1,0), vec2(0,1),
                                vec2(0,1), vec2(1,0), vec2(1,1));
    Item item = items[gl_InstanceIndex];
    tint = unpackUnorm4x8(item.color).bgra;
    if (linearize) {
        tint.rgb = mix(pow((tint.rgb + 0.055) / 1.055, vec3(2.4)), tint.rgb / 12.92,
                       lessThanEqual(tint.rgb, vec3(0.04045)));
    }
    typeOffset = uvec2(item.kind, item.offset);
    vec2 uv = quad[gl_VertexIndex];
    vec2 pos = item.rect.xy;
    if (item.kind == 2u) {
        vec2 delta = item.rect.zw - pos;
        float len = length(delta);
        vec2 u = len > 0.0001 ? delta / len : vec2(1, 0);
        float radius = 0.5 * item.param;
        float pad = radius + 0.5;
        local = mix(vec2(-pad), vec2(len + pad, pad), uv);
        dimensions = vec3(len, 0, radius);
        pos += u * local.x + vec2(-u.y, u.x) * local.y;
    } else {
        dimensions = vec3(item.rect.zw, item.param);
        local = uv * item.rect.zw;
        pos += local;
    }
    gl_Position = vec4(2.0 * (pos + view.origin) / view.extent - 1.0, 0, 1);
}
