// SPDX-License-Identifier: GPL-3.0-only
#version 450
layout(push_constant) uniform Paint { vec4 rgba; } paint;
layout(location = 0) out vec4 pixel;
void main() {
    pixel = paint.rgba;
}
