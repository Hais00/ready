// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>

// The same two DXBC shaders are compiled by Wine for both Direct3D probes.
// The triangle covers the center and leaves all four corners untouched.
static HRESULT compile_probe(const char *entry, const char *profile, ID3DBlob **output)
{
    const char source[] =
        "float4 vertex(uint id : SV_VertexID) : SV_Position {\n"
        "  if (id == 0) return float4(-0.75, -0.75, 0, 1);\n"
        "  if (id == 1) return float4( 0.75, -0.75, 0, 1);\n"
        "  return float4(0, 0.75, 0, 1);\n"
        "}\n"
#if defined(READY_TEXTURE)
        "Texture2D<float4> paint : register(t0);\n"
        "SamplerState nearestSample : register(s0);\n"
        "float4 pixel() : SV_Target { return paint.Sample(nearestSample, float2(0.75, 0.75)); }\n";
#elif defined(READY_CONSTANTS)
        "cbuffer Frame : register(b0) { float4 tint; };\n"
        "float4 pixel() : SV_Target { return tint; }\n";
#else
        "float4 pixel() : SV_Target { return float4(1, 0, 1, 1); }\n";
#endif
    ID3DBlob *error = NULL;
    HRESULT hr = D3DCompile(source, strlen(source), "ReadyProbe", NULL, NULL, entry, profile,
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, output, &error);
    if (error) {
#ifdef __cplusplus
        if (FAILED(hr)) fprintf(stderr, "%.512s\n", (char *)error->GetBufferPointer());
        error->Release();
#else
        if (FAILED(hr)) fprintf(stderr, "%.512s\n", (char *)ID3D10Blob_GetBufferPointer(error));
        ID3D10Blob_Release(error);
#endif
    }
    return hr;
}

static int sample_frame(unsigned frame)
{
#if defined(READY_TEXTURE) || defined(READY_CONSTANTS)
    return frame < 120;
#else
    return frame == 0 || frame == 59 || frame == 119;
#endif
}

static unsigned probe_color(unsigned frame)
{
#if defined(READY_TEXTURE) || defined(READY_CONSTANTS)
    return 0xff0000ffu | ((frame + 1) << 8) | ((255 - frame) << 16);
#else
    (void)frame;
    return 0xffff00ffu;
#endif
}
