// SPDX-License-Identifier: GPL-3.0-only
#include "Program.h"
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>
#include <spirv-tools/libspirv.hpp>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <string_view>

namespace readygl {
namespace {
using Words = std::vector<std::string>;
bool identifier(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

std::string name(const Field &field)
{
    size_t n = strnlen(field.name, sizeof(field.name));
    require(n && n < sizeof(field.name) && std::all_of(field.name, field.name + n, identifier));
    return {field.name, n};
}

struct Type { const char *glsl; size_t floats; };
Type type(uint32_t value)
{
    switch (value) {
    case 0x1406: return {"float", 1};
    case 0x8B50: return {"vec2", 2};
    case 0x8B51: return {"vec3", 3};
    case 0x8B52: return {"vec4", 4};
    case 0x8B5C: return {"mat4", 16};
    default: throw std::runtime_error("unsupported uniform");
    }
}

// Parse declarations only. Both stages must still compile and link under
// glslang's Vulkan rules. Decline directives and storage that would need
// descriptors, and keep user-defined loops out of the driver.
Words tokens(std::string_view source)
{
    Words result;
    for (size_t i = 0; i < source.size();) {
        auto rest = source.substr(i);
        if (std::isspace(static_cast<unsigned char>(source[i]))) { ++i; continue; }
        if (rest.starts_with("//")) { i += std::min(rest.find('\n'), rest.size()); continue; }
        if (rest.starts_with("/*")) {
            auto end = rest.find("*/", 2);
            require(end != rest.npos);
            i += end + 2;
            continue;
        }
        if (source[i] == '#') {
            auto line = rest.substr(0, rest.find('\n'));
            require(result.empty() && (line == "#version 300 es" || line == "#version 100"));
            i += line.size();
            continue;
        }
        require(source[i] > 0 && source[i] != '\\');
        size_t begin = i++;
        if (identifier(source[begin]) || source[begin] == '.') {
            while (i < source.size()) {
                const bool exponent = (source[i] == '+' || source[i] == '-') && (source[i-1] == 'e' || source[i-1] == 'E') &&
                    (std::isdigit(static_cast<unsigned char>(source[begin])) || source[begin] == '.');
                if (!identifier(source[i]) && source[i] != '.' && !exponent) break;
                ++i;
            }
        } else if (i < source.size() && (source[i] == '=' || (source[i] == source[begin] &&
                   std::string_view("+-&|<>").find(source[i]) != source.npos))) ++i;
        auto token = rest.substr(0, i - begin);
        require(token != "buffer" && token != "for" && token != "while" && token != "do" && token != "shared"
            && token != "subroutine" && token != "atomic_uint" && !token.starts_with("ready_")
            && !token.starts_with("sampler") && !token.starts_with("image") && token != "gl_FragDepth"
            && token != "gl_FragData" && token != "gl_VertexIndex" && token != "gl_InstanceIndex");
        result.emplace_back(token);
        require(result.size() <= 8192);
    }
    return result;
}

struct StageLayout {
    std::map<std::string, unsigned> attributes;
    std::map<std::string, std::string> uniforms;
    std::map<std::string, unsigned> varyings;
    std::string block;

    std::string convert(const std::string &text, bool vertex)
    {
        auto words = tokens(text);
        std::string result, prefix = "#version 450\n" + block;
        bool oldColor = false;
        int depth = 0;
        for (size_t i = 0; i < words.size();) {
            auto token = words[i++];
            if (token == "precision" && !depth) {
                require(i + 2 < words.size() && words[i + 2] == ";");
                i += 3;
                continue;
            }
            if (token == "layout") {
                require(!depth && i + 5 < words.size() && words[i] == "(" && words[i+1] == "location"
                    && words[i+2] == "=" && words[i+4] == ")" && (words[i+5] == "in" || words[i+5] == "out"));
                i += 5;
                continue;
            }
            if (!depth && (token == "attribute" || token == "varying" || token == "in" || token == "out" || token == "uniform")) {
                if (i < words.size() && (words[i] == "highp" || words[i] == "mediump" || words[i] == "lowp")) ++i;
                require(i + 2 < words.size() && words[i+2] == ";");
                const auto &kind = words[i], &field = words[i + 1];
                i += 3;
                if (token == "uniform") {
                    require(uniforms.contains(field) && uniforms.at(field) == kind);
                    continue;
                }
                const bool input = token == "in" || token == "attribute" || (token == "varying" && !vertex);
                unsigned location = 0;
                if (vertex && input) {
                    require(attributes.contains(field));
                    location = attributes.at(field);
                } else if (vertex) {
                    location = unsigned(varyings.size());
                    require(location < 16 && varyings.emplace(field, location).second);
                } else if (input) {
                    require(varyings.contains(field));
                    location = varyings.at(field);
                } else require(kind == "vec4");
                result += "layout(location=" + std::to_string(location) + ") " + (input ? "in " : "out ") + kind + " " + field + ";\n";
                continue;
            }
            if (token == "main") token = "ready_main";
            if (token == "gl_FragColor") { oldColor = true; token = "ready_color"; }
            if (token == "gl_VertexID") token = "gl_VertexIndex";
            if (token == "gl_InstanceID") token = "gl_InstanceIndex";
            if (token == "{") ++depth;
            if (token == "}") --depth;
            require(depth >= 0 && depth <= 64);
            result += token + " ";
        }
        if (oldColor) prefix += "layout(location=0) out vec4 ready_color;\n";
        result += vertex ? "\nvoid main(){ ready_main(); gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5; }"
                         : "\nvoid main(){ ready_main(); }";
        return prefix + result;
    }
};
}

Program::Program(std::string vert, std::string frag, const std::vector<Field> &attributes, const std::vector<Uniform> &uniforms)
{
    StageLayout layout;
    for (auto &attribute : attributes)
        require(type(attribute.type).floats <= 4 && layout.attributes.emplace(name(attribute), unsigned(layout.attributes.size())).second);
    if (!uniforms.empty()) {
        layout.block = "layout(push_constant, std430) uniform ReadyValues {\n";
        size_t offset = 0;
        for (const auto &uniform : uniforms) {
            const auto info = type(uniform.field.type);
            const auto field = name(uniform.field);
            require(layout.uniforms.emplace(field, info.glsl).second && offset + info.floats <= constants.size());
            layout.block += "layout(offset=" + std::to_string(offset * 4) + ") " + info.glsl + " " + field + ";\n";
            std::copy_n(uniform.values, info.floats, constants.begin() + offset);
            offset += std::max<size_t>(4, info.floats);
        }
        layout.block += "};\n";
    }
    vertex = layout.convert(vert, true);
    fragment = layout.convert(frag, false);
}

void Program::compile(std::vector<uint32_t> &vs, std::vector<uint32_t> &fs) const
{
    static const bool initialized = glslang::InitializeProcess();
    require(initialized);
    glslang::TShader v(EShLangVertex), f(EShLangFragment);
    glslang::TProgram program;
    const auto flags = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    auto parse = [&](glslang::TShader &shader, const std::string &source, EShLanguage stage) {
        const auto *text = source.c_str();
        shader.setStrings(&text, 1);
        shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 450);
        shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
        shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
        require(shader.parse(GetDefaultResources(), 450, false, flags));
        program.addShader(&shader);
    };
    parse(v, vertex, EShLangVertex);
    parse(f, fragment, EShLangFragment);
    require(program.link(flags));
    auto emit = [&](EShLanguage stage, std::vector<uint32_t> &out) {
        auto *intermediate = program.getIntermediate(stage);
        require(intermediate);
        glslang::GlslangToSpv(*intermediate, out);
        require(!out.empty() && out.size() <= 65536 && spvtools::SpirvTools(SPV_ENV_VULKAN_1_1).Validate(out));
    };
    emit(EShLangVertex, vs);
    emit(EShLangFragment, fs);
}
}
