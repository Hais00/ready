#version 450
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
layout(location = 0) in vec4 paint;
layout(location = 0) out vec4 color;
void main() { color = paint; }
