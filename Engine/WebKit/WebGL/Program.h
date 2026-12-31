// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace readygl {
struct Field {
    char name[64];
    uint32_t type;
};
struct Uniform {
    Field field;
    float values[16];
};
struct Request {
    uint32_t op, width, height, flags, reserved, size;
};
struct Packet {
    uint32_t magic, mode, count, attributes, uniforms, vertexLength, fragmentLength, targetFlags;
};
static_assert(sizeof(Request) == 24 && sizeof(Packet) == 32 && sizeof(Field) == 68 && sizeof(Uniform) == 132);
constexpr size_t limit = 32u << 20;
inline void require(bool test) { if (!test) throw std::runtime_error("unsupported WebGL draw"); }

struct Program {
    std::string vertex, fragment;
    std::array<float, 32> constants{};
    Program(std::string, std::string, const std::vector<Field>&, const std::vector<Uniform>&);
    void compile(std::vector<uint32_t>&, std::vector<uint32_t>&) const;
};
}
