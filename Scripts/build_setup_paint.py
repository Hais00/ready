#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compile the pinned Metallic Paint fragment and prepare the Ready glyph texture."""
import base64
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from build_color_backdrop import ROOT, LICENSE_SHA256, fetch, verify

COMPONENT = "src/content/Animations/MetallicPaint/MetallicPaint.jsx"
DIGEST = "be925abf25cac136890c0b0c78fa7da668f2cfdb2948c0b62fbef1eb2ce50170"
FONT = ROOT / "Resources/Fonts/Geist-ExtraBold.ttf"


def source(name, digest):
    local = os.environ.get("READY_METALLIC_PAINT_DIR")
    if not local:
        return fetch(name, digest)
    path = Path(local) / Path(name).name
    verify(path, digest)
    return path.read_text()


def fragment(code):
    # The original shader body runs unchanged. Replace the WebGL interface
    # with a Metal-compatible std140 block. Only tint and animation vary.
    body = code.split("out vec4 fragColor;", 1)[1].split("`;", 1)[0]
    return """#version 440
layout(location=0) in vec2 v_imageUV;
layout(location=0) out vec4 fragColor;
layout(binding=1) uniform sampler2D u_image;
layout(std140,binding=0) uniform Paint {
    vec4 u_colorTint;
    vec2 u_resolution;
    float u_time;
    float u_reveal;
    vec2 u_tilt;
};
const vec4 u_colorBack = vec4(0);
const float u_softness = 0.1;
const float u_repetition = 2.0;
const float u_shiftRed = 0.15;
const float u_shiftBlue = 0.15;
const float u_distortion = 0.07;
const float u_contour = 0.6;
const float u_angle = 70.0;
const float u_light = 0.0;
""" + body


def shape(code):
    # Run only text shaping and the Poisson depth solver, offline. The font
    # and lettering are local inputs and no page or React runtime is needed.
    limits = code[code.index("const WORKING_SIZE"):code.index("const VERTEX")]
    functions = code[code.index("const drawTextSource"):code.index("const compile")]
    font = base64.b64encode(FONT.read_bytes()).decode("ascii")
    return limits + code[code.index("const clamp"):code.index("const parseColor")] + functions + f"""
const face = new FontFace("Geist", "url(data:font/ttf;base64,{font})", {{weight:"800"}});
document.fonts.add(await face.load());
const canvas = await drawTextSource("ready", "Geist", 800);
const result = await processShape(canvas, () => true);
canvas.getContext("2d").putImageData(result.image,0,0);
return canvas.toDataURL("image/png").split(",")[1];
"""


def build(output, qsb):
    output.mkdir(exist_ok=True, parents=True)
    code = source(COMPONENT, DIGEST)
    license_text = source("LICENSE.md", LICENSE_SHA256)
    with tempfile.TemporaryDirectory(prefix="setup-gold-", dir=output) as temp:
        work = Path(temp)
        shader, package = work / "setup.frag", work / "setup.qsb"
        shader.write_text(fragment(code))
        subprocess.run([qsb, "--msl", "20", "-o", package, shader], check=True)
        subprocess.run([qsb, "-x", "msl,20", "-o", work / "Gold.metal", package], check=True)
        # Qt supplies the texture coordinates and composite opacity. Keep
        # the same Gold fragment as Metal and bind its uniforms by name.
        qt = fragment(code).replace("v_imageUV", "qt_TexCoord0")
        qt = qt.replace("uniform Paint {", "uniform Paint {\n    mat4 qt_Matrix;\n    float qt_Opacity;")
        qt = qt.replace("fragColor = vec4(color, opacity);", "fragColor = vec4(color, opacity) * qt_Opacity;")
        if " * qt_Opacity;" not in qt:
            raise ValueError("Unexpected setup shader output")
        shader.write_text(qt)
        subprocess.run([qsb, "--msl", "20", "-o", work / "Gold.frag.qsb", shader], check=True)
        (work / "LICENSE.md").write_text(license_text)
        (work / "mask.js").write_text(shape(code))
        subprocess.run(["xcrun", "clang", "-fobjc-arc", "-framework", "AppKit", "-framework", "WebKit",
                        ROOT / "Scripts/render_setup_mask.m", "-o", work / "render"], check=True)
        subprocess.run([work / "render", work / "mask.js", work / "ready.png"], check=True, timeout=40)
        for name in ("Gold.metal", "Gold.frag.qsb", "LICENSE.md", "ready.png"):
            shutil.copyfile(work / name, output / name)
