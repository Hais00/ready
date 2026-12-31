#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the two GPU variants of Ready's background.

A supplied Color Bends export takes precedence. Without it, adapt the pinned
upstream shader at build time or use the standalone offline backdrop.
"""
import argparse
import hashlib
import http.client
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DISPLAY = ROOT / "Engine/Host/DisplayLibrary"
EXPORT_SHA256 = "16284ad4de926a3960c0e4c57dff98a6728c4edc37d9e171357f600bc6f23499"
LICENSE_SHA256 = "4bdd1fa59a6b7d5954bc3b213dbc34e455c635a94bbcecf9293553797d0fad02"
CUSTOM_OUTPUTS = ("ColorBends.metal", "LICENSE-color-bends.md", "ready-color-bends.frag.qsb")

HEADER = """#version 440
layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;
layout(std140, binding = 0) uniform Params {
    mat4 qt_Matrix;
    float qt_Opacity;
    float time;
    vec2 extent;
    vec4 mood;
} u;
const uint colorBendsMaxColors = 8u;
#define saturate(x) clamp(x, 0.0, 1.0)
"""

MAIN = """vec3 moodHue(vec3 color, float angle) {
    const vec3 axis = vec3(0.57735027);
    return clamp(color * cos(angle) + cross(axis, color) * sin(angle) + axis * dot(axis, color) * (1.0 - cos(angle)),
                 0.0, 1.0);
}
void main() {
    // Match customUniforms in CanvasColorBackdrop.swift, which explains why
    // frequency, scale and angle never change and why the clock swings.
    ColorBendsUniforms uniforms;
    uniforms.drawableSize = u.extent;
    uniforms.pointer = vec2(0.0);
    float angle = 0.648 + 1.57079633;
    uniforms.rotation = vec2(cos(angle), sin(angle));
    uniforms.elapsedTime = 17.75 + 6.64 * cos(0.1507 * u.time);
    uniforms.speed = 0.2;
    uniforms.scale = 1.014;
    uniforms.frequency = 0.836;
    uniforms.warpStrength = 1.07 + 0.05 * u.mood.w;
    uniforms.mouseInfluence = 0.856;
    uniforms.parallax = 0.5;
    uniforms.noise = 0.004; // below one 8-bit step: no grain, no banding
    uniforms.intensity = 3.0;
    uniforms.bandWidth = 5.0 + 0.4 * u.mood.y;
    uniforms.iterations = 1;
    uniforms.colorCount = 3u;
    uniforms.transparent = 0u;
    uniforms.reserved = 0u;
    for (uint i = 0u; i < colorBendsMaxColors; ++i) uniforms.colors[i] = vec4(0.0);
    uniforms.colors[0] = vec4(moodHue(vec3(0.679, 0.552, 1.0), 0.75 * u.mood.x), 0.0);
    uniforms.colors[1] = vec4(moodHue(vec3(0.0, 0.099, 0.0), 0.75 * u.mood.x), 0.0);
    uniforms.colors[2] = vec4(moodHue(vec3(0.625, 0.252, 0.757), 0.75 * u.mood.x + 0.5 * u.mood.z), 0.0);
    fragColor = colorBendsFragment(qt_TexCoord0 * u.extent, uniforms) * u.qt_Opacity;
}
"""


def glsl_from_export(source):
    """Translate the fragment and helpers of the verified Metal export."""
    structures = source[source.index("struct ColorBendsUniforms"):source.index("struct ColorBendsVertexOut")]
    helpers = source[source.index("static float2 colorBendsWave"):source.index("fragment float4 colorBendsFragment")]
    body = source[source.index(") {", source.index("fragment float4 colorBendsFragment")) :]
    shader = structures + helpers + "float4 colorBendsFragment(float2 positionIn, ColorBendsUniforms uniforms" + body
    shader = shader.replace("in.position.", "positionIn.").replace("static ", "")
    for lanes in (2, 3, 4):
        shader = re.sub(rf"\bfloat{lanes}\b", f"vec{lanes}", shader)
    shader = re.sub(r"(?<=\d)f\b", "", shader)
    # GLSL does not convert integer literals to unsigned in conditional arms.
    shader = shader.replace("colorCount == 0 ? 3 : colorCount", "colorCount == 0u ? 3u : colorCount")
    shader = shader.replace("colorCount == 0)", "colorCount == 0u)").replace("colorCount > 0)", "colorCount > 0u)")
    shader = shader.replace("uniforms.transparent != 0 ?", "uniforms.transparent != 0u ?")
    return HEADER + shader + "\n" + MAIN


# Rebuild the same preset in a clean checkout, without requiring the author's
# local studio export. Compile only a checksum-verified fragment, never the JS.
UPSTREAM = "https://raw.githubusercontent.com/DavidHDev/react-bits/283ef4333d9a0d4cf8a7a22a45529cd14f266692"
COMPONENT = "src/content/Backgrounds/ColorBends/ColorBends.jsx"
COMPONENT_SHA256 = "69a42dc5a63bc616936aac875876e7338b20fc46cb359be35a06cb5e882d8158"


def fetch(path, digest):
    with urllib.request.urlopen(f"{UPSTREAM}/{path}", timeout=8) as response:
        data = response.read(500_000)
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Unexpected digest for {path}")
    return data.decode("utf-8")


def preset_from_component(component):
    """Adapt the fixed React Bits fragment to Ready's Metal and Qt layouts."""
    start = component.index("void main() {") + len("void main() {")
    body = component[start:component.index("\n}", start)]
    # Parameters match CanvasBackdropRenderer.customUniforms on the native side
    # and the supplied studio preset in MAIN on the Vulkan side.
    layout = """struct ColorBendsUniforms {
    vec2 drawableSize, pointer, rotation;
    float elapsedTime, speed, scale, frequency, warpStrength;
    float mouseInfluence, parallax, noise, intensity, bandWidth;
    int iterations;
    uint colorCount, transparent, reserved;
    vec4 colors[8];
};
"""
    fields = {
        "Canvas": "drawableSize", "Time": "elapsedTime", "Speed": "speed", "Rot": "rotation",
        "Scale": "scale", "Frequency": "frequency", "WarpStrength": "warpStrength",
        "Pointer": "pointer", "MouseInfluence": "mouseInfluence", "Parallax": "parallax",
        "Noise": "noise", "Iterations": "iterations", "Intensity": "intensity", "BandWidth": "bandWidth",
    }
    for key, field in fields.items():
        body = re.sub(r"\bu" + key + r"\b", "uniforms." + field, body)
    body = body.replace("uColorCount", "int(uniforms.colorCount)").replace("MAX_COLORS", "8")
    body = body.replace("uColors[i]", "uniforms.colors[i].rgb")
    body = body.replace("uTransparent", "int(uniforms.transparent)").replace("gl_FragCoord.xy", "pixel")
    body = body.replace("gl_FragColor =", "return")
    setup = """    vec2 pixel = vec2(pos.x, uniforms.drawableSize.y - pos.y);
    vec2 vUv = pixel / uniforms.drawableSize;
"""
    glsl = (HEADER + layout + "vec4 colorBendsFragment(vec2 pos, ColorBendsUniforms uniforms) {\n"
            + setup + body + "\n}\n" + MAIN)
    metal = """// Color Bends by David Haz. See LICENSE-color-bends.md.
#include <metal_stdlib>
using namespace metal;
""" + layout + """
vertex float4 colorBendsVertex(uint index [[vertex_id]]) {
    return float4(index == 1 ? 3.0f : -1.0f, index == 2 ? 3.0f : -1.0f, 0.0f, 1.0f);
}
fragment float4 colorBendsFragment(float4 pos [[position]], constant ColorBendsUniforms &uniforms [[buffer(0)]]) {
""" + setup + body + "\n}\n"
    metal = re.sub(r"\bvec([234])\b", r"float\1", metal)
    return glsl, metal



def verify(file, digest):
    if not file.is_file() or hashlib.sha256(file.read_bytes()).hexdigest() != digest:
        raise ValueError(f"{file.name} does not match the supported Color Bends export")


def build(output, qt, external=None, *, download=True):
    """Stage both renderers, or only Metal for an Apple-only app."""
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ready-background-", dir=output) as name:
        work = Path(name)
        fallback = DISPLAY / "ready-color-backdrop.frag"
        if qt:
            command = [str(qt / "bin/qsb"), "--msl", "20", "-o"]
            subprocess.run([*command, str(work / f"{fallback.name}.qsb"), str(fallback)], check=True)
        glsl = None
        if external:
            source = external / "ColorBends.metal"
            license_file = external / "LICENSE-react-bits.md"
            verify(source, EXPORT_SHA256)
            verify(license_file, LICENSE_SHA256)
            glsl = glsl_from_export(source.read_text())
            shutil.copyfile(source, work / CUSTOM_OUTPUTS[0])
            shutil.copyfile(license_file, work / CUSTOM_OUTPUTS[1])
        elif download and os.environ.get("READY_COLOR_BENDS_DOWNLOAD") != "0":
            try:
                component = fetch(COMPONENT, COMPONENT_SHA256)
                license_text = fetch("LICENSE.md", LICENSE_SHA256)
            except (OSError, ValueError, http.client.HTTPException) as error:
                print(f"Color Bends source unavailable ({type(error).__name__}), using the offline shader.")
            else:
                glsl, metal = preset_from_component(component)
                (work / CUSTOM_OUTPUTS[0]).write_text(metal, encoding="utf-8")
                (work / CUSTOM_OUTPUTS[1]).write_text(license_text, encoding="utf-8")
        outputs = CUSTOM_OUTPUTS if qt else CUSTOM_OUTPUTS[:2]
        if glsl is not None:
            if qt:
                converted = work / "ready-color-bends.frag"
                converted.write_text(glsl, encoding="utf-8")
                subprocess.run([*command, str(work / CUSTOM_OUTPUTS[2]), str(converted)], check=True)
            for name in outputs:
                (work / name).replace(output / name)
        else:
            # A resident app may have been used as build input. In that case
            # remove the previously staged export as one matching set.
            for name in outputs:
                (output / name).unlink(missing_ok=True)
        if qt:
            (work / f"{fallback.name}.qsb").replace(output / f"{fallback.name}.qsb")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qt", type=Path, help="Qt SDK prefix for Vulkan. Omit for a Metal-only bundle.")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--export", type=Path)
    args = parser.parse_args()
    external = os.environ.get("READY_COLOR_BENDS_DIR")
    build(args.output, args.qt, args.export or (Path(external) if external else None))


if __name__ == "__main__":
    main()
