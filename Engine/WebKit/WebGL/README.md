# WebGL on a Ready card

While the library is on a card's monitor, Ready's WebKit can execute eligible
WebGL and WebGL2 triangle draws in a separate Vulkan process. The Mac window
uses ANGLE as usual. The original context, program, buffers, uniforms and
drawing buffer remain in WebKit. Switching displays does not relink the
page's program or require the page to restore a context.

The [WebKit patch](../ready-macos.patch) records the shader pair at link time.
At draw time the GL worker reads the current attribute bindings, indexes,
uniforms and RGBA pixels. It submits a bounded packet through the GPU
process and UI process. Only the launcher starts the owner client and selects
the socket, driver and Vulkan loader. The helper uses exclusive driver loading,
checks the owner's PCI vendor and device IDs, and requests a graphics queue
with Vulkan 1.3 dynamic rendering and robust buffer access.

[Program.cpp](Program.cpp) converts supported GLSL ES declarations, remaps
clip depth and lowers ordinary uniforms to push constants. It compiles
and links both stages with glslang and validates the emitted SPIR-V with
SPIRV-Tools. [ReadyWebGL.cpp](ReadyWebGL.cpp) caches the last pipeline,
issues a Vulkan graphics draw, then returns RGBA pixels. WebKit imports them
before the next GL operation. This path copies the frame in both
directions per draw. There is no promised performance improvement.

## Scope

* The default canvas stays RGBA8. An offscreen framebuffer can use an
  RGBA8, RGB10_A2 or RGBA16F renderbuffer with a matching viewport.
  Single-sample RGB10_A2 and RGBA16F texture attachments also work when
  the viewport starts at the origin and fits inside the attached level.
  RGB10_A2 requires WebGL2. Half-float targets require the relevant
  WebGL extensions and native half-float readback and upload in ANGLE.
  Masked writes, multiple draw buffers, active depth, stencil, blending,
  culling or scissor tests use local ANGLE.
* Four-sample antialiasing can use Vulkan for a first eligible draw
  following a full uniform clear. WebKit resolves and checks the previous
  color first. The card draws with four samples and resolves them before
  transfer. A private full-screen pass copies that result back to the
  multisample renderbuffer while preserving the page's GL bindings.
  Later draws use ANGLE until the next clear. Those draws see the same
  resolved color in each sample, so overlapping edges can differ. The
  implementation leaves the page's antialias setting unchanged.
* `drawArrays` and `drawElements` with triangle lists, strips or fans,
  up to 65,536 vertices and eight enabled floating-point attributes.
  Element offsets and strides use the actual GL buffer layout. Indexed
  draws are expanded and a draw relying on the original vertex ID stays
  local when expansion would change it.
* GLSL ES 100 and 300 with ordinary vertex inputs, varyings, one RGBA
  output, up to eight float, vec2–4 or mat4 uniforms and no more than
  128 bytes of aligned uniform data. Each shader is limited to 32 KiB.
  Texture sampling, uniform blocks, loops and custom preprocessor
  directives are outside this subset. A declined program keeps using
  ANGLE for the current route and attachment format.
* The 32 MiB request payload includes the shader state and input pixels.
  Replies have the same maximum size. Each draw is limited to 4096 pixels
  wide and 2560 pixels high, subject to the payload limits. Rejected state,
  absent support, timeout or a change of route during a request leaves
  the original ANGLE draw available.
  Clearing, general GL state and presentation remain in WebKit.

## Pixel layout

Operation 16 carries an RGL1 header. The little-endian word at byte 52
of the full request uses bits 0–7 for samples (0 or 4), bits 8–15 for
attachment format and zeroes for the remaining bits. Both directions
use tightly packed rows starting at GL's lower left.

| Format ID | WebGL | Vulkan | Bytes per pixel |
| --- | --- | --- | --- |
| 0 | RGBA8 | R8G8B8A8_UNORM | 4 |
| 1 | RGB10_A2 | A2B10G10R10_UNORM_PACK32 | 4 |
| 2 | RGBA16F | R16G16B16A16_SFLOAT | 8 |

Format 1 stores red in the low ten bits and alpha in the high two.
Format 2 carries four IEEE binary16 components and preserves negative
and above-white values. These are framebuffer values in the page's
chosen encoding. Display color conversion is a separate step. A change
of format invalidates both Vulkan attachments and the graphics pipeline.

## Build and verification

Use a dedicated build directory on the SSD, the Vulkan SDK produced by
Ready and a local [SwiftShader build](../../../Scripts/build_cpu_icd.py).
The first run downloads and checks the [pinned source archives](source.json).
The worker links glslang and the SPIRV-Tools validator statically. Their
sources are built unmodified. Keep the corresponding versions, this
recipe and the [glslang](glslang.txt), [SPIRV-Tools](spirv-tools.txt) and
[SPIRV-Headers](spirv-headers.txt) notices with any distribution.

```sh
D=Engine/WebKit/WebGL
python3 -B "$D/build.py" --output "$OUT" --vulkan "$VK"
python3 -B "$D/tests/test_draw.py" --program "$OUT/ReadyWebGL" --vulkan "$VK" --driver "$ICD"
python3 -B "$D/tests/test_webkit.py" --program "$OUT/ReadyWebGL" --vulkan "$VK" --driver "$ICD" --frameworks "$WEBKIT_PRODUCTS"
```

The first test checks exact packed 10-bit and signed half-float shader
results, untouched pixels, format changes in one process, a payload over
16 MiB, partial edge coverage and refused requests. The second runs a local page
in a WKWebView with patched frameworks. The test client stamps one returned
pixel to distinguish an accepted Vulkan result from a local redraw. It
checks both draw methods, WebGL2 high precision textures and renderbuffers,
pixel buffer bindings, scissor fallback and the return to ANGLE on the same
contexts. The WebGL2 fixture requires a renderable RGBA16F extension.
Both tests use a software ICD. Physical card operation requires separate
verification.
