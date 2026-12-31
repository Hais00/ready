// SPDX-License-Identifier: GPL-3.0-only
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdio>
#include "draw_probe.h"

#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    std::fprintf(stderr, "D3D12 line %d failed %08lx\n", __LINE__, (unsigned long)hr); return 1; } } while (0)

int main()
{
    HWND window = CreateWindowA("STATIC", "Ready D3D12", WS_POPUP | WS_VISIBLE,
                                0, 0, 640, 360, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return 2;
    IDXGIFactory4 *factory = nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    CHECK(factory->EnumAdapters1(0, &adapter));
    DXGI_ADAPTER_DESC1 desc{};
    CHECK(adapter->GetDesc1(&desc));
    std::printf("READY_DXGI_ADAPTER gpu=%04x:%04x\n", desc.VendorId, desc.DeviceId);
    std::fflush(stdout);
    ID3D12Device *device = nullptr;
    CHECK(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *queue = nullptr;
    CHECK(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)));
    DXGI_SWAP_CHAIN_DESC1 info{};
    info.Width = 640;
    info.Height = 360;
    info.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    info.SampleDesc.Count = 1;
    info.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    info.BufferCount = 2;
    info.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1 *base = nullptr;
    CHECK(factory->CreateSwapChainForHwnd(queue, window, &info, nullptr, nullptr, &base));
    IDXGISwapChain3 *chain = nullptr;
    CHECK(base->QueryInterface(IID_PPV_ARGS(&chain)));
    base->Release();
    ID3D12DescriptorHeap *heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 2;
    CHECK(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[2];
    ID3D12Resource *buffers[2]{};
    for (UINT i = 0; i < 2; ++i) {
        rtv[i] = heap->GetCPUDescriptorHandleForHeapStart();
        rtv[i].ptr += i * device->GetDescriptorHandleIncrementSize(heapDesc.Type);
        CHECK(chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])));
        device->CreateRenderTargetView(buffers[i], nullptr, rtv[i]);
    }

    D3D12_ROOT_SIGNATURE_DESC signatureDesc{};
#ifdef READY_CONSTANTS
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    signatureDesc.NumParameters = 1;
    signatureDesc.pParameters = &parameter;
#endif
    ID3DBlob *signature = nullptr;
    CHECK(D3D12SerializeRootSignature(&signatureDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr));
    ID3D12RootSignature *root = nullptr;
    CHECK(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root)));
    signature->Release();
    ID3DBlob *vs = nullptr, *ps = nullptr;
    CHECK(compile_probe("vertex", "vs_5_0", &vs));
    CHECK(compile_probe("pixel", "ps_5_0", &ps));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDesc{};
    pipelineDesc.pRootSignature = root;
    pipelineDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pipelineDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto &blend = pipelineDesc.BlendState.RenderTarget[0];
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipelineDesc.SampleMask = UINT_MAX;
    pipelineDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipelineDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipelineDesc.RasterizerState.DepthClipEnable = TRUE;
    pipelineDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipelineDesc.DepthStencilState.FrontFace = pipelineDesc.DepthStencilState.BackFace =
        {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    pipelineDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipelineDesc.NumRenderTargets = 1;
    pipelineDesc.RTVFormats[0] = info.Format;
    pipelineDesc.SampleDesc.Count = 1;
    ID3D12PipelineState *pipeline = nullptr;
    CHECK(device->CreateGraphicsPipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)));
    vs->Release();
    ps->Release();

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_READBACK;
    heapProperties.CreationNodeMask = heapProperties.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC readDesc{};
    readDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readDesc.Width = 2 * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    readDesc.Height = readDesc.DepthOrArraySize = readDesc.MipLevels = 1;
    readDesc.SampleDesc.Count = 1;
    readDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *readback = nullptr;
    CHECK(device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &readDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
#ifdef READY_CONSTANTS
    // Keep a second, write-only allocation mapped. The later offsets
    // remain untouched until dozens of submissions have completed.
    constexpr UINT64 size = 2 * 1024 * 1024;
    auto uploadDesc = readDesc;
    uploadDesc.Width = size;
    heapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;
    ID3D12Resource *upload = nullptr;
    CHECK(device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &uploadDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)));
    void *constants = nullptr;
    const D3D12_RANGE noReads{0, 0};
    CHECK(upload->Map(0, &noReads, &constants));
    const D3D12_GPU_VIRTUAL_ADDRESS address = upload->GetGPUVirtualAddress();
    if (!address) return 8;
#endif

    ID3D12CommandAllocator *pool = nullptr;
    ID3D12GraphicsCommandList *list = nullptr;
    ID3D12Fence *fence = nullptr;
    CHECK(device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(&pool)));
    CHECK(device->CreateCommandList(0, queueDesc.Type, pool, nullptr, IID_PPV_ARGS(&list)));
    CHECK(list->Close());
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE complete = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!complete) return 3;
    for (UINT frame = 0; frame < 120; ++frame) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const UINT index = chain->GetCurrentBackBufferIndex();
        if (index >= 2) return 4;
        CHECK(pool->Reset());
        CHECK(list->Reset(pool, pipeline));
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = buffers[index];
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        list->ResourceBarrier(1, &barrier);
        const float rgba[4] = {0, 0, float(frame & 1), 1};
        list->ClearRenderTargetView(rtv[index], rgba, 0, nullptr);
        const D3D12_VIEWPORT viewport{0, 0, 640, 360, 0, 1};
        const D3D12_RECT rect{0, 0, 640, 360};
        list->SetGraphicsRootSignature(root);
#ifdef READY_CONSTANTS
        constexpr UINT64 offsets[] = {0, 512 * 1024, 1024 * 1024, size - D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT};
        const auto offset = offsets[frame / 30];
        const float color[] = {1.f, (frame + 1) / 255.f, (255 - frame) / 255.f, 1.f};
        memcpy(static_cast<unsigned char *>(constants) + offset, color, sizeof(color));
        list->SetGraphicsRootConstantBufferView(0, address + offset);
#endif
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &rect);
        list->OMSetRenderTargets(1, &rtv[index], FALSE, nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (sample_frame(frame)) {
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = buffers[index];
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.pResource = readback;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = {info.Format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
            const D3D12_BOX center{320, 180, 0, 321, 181, 1}, corner{0, 0, 0, 1, 1, 1};
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, &center);
            dst.PlacedFootprint.Offset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, &corner);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        }
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        list->ResourceBarrier(1, &barrier);
        CHECK(list->Close());
        ID3D12CommandList *lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        CHECK(chain->Present(1, 0));
        CHECK(queue->Signal(fence, frame + 1));
        CHECK(fence->SetEventOnCompletion(frame + 1, complete));
        if (WaitForSingleObject(complete, INFINITE) != WAIT_OBJECT_0) return 5;
        if (fence->GetCompletedValue() != frame + 1) return 6;
        if (sample_frame(frame)) {
            void *mapping = nullptr;
            const D3D12_RANGE range{0, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT + 4}, none{0, 0};
            CHECK(readback->Map(0, &range, &mapping));
            const auto *pixels = static_cast<const UINT *>(mapping);
            const UINT center = pixels[0], corner = pixels[D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT / 4];
            std::printf("READY_D3D12_PIXELS frame=%u center=%08x corner=%08x\n", frame, center, corner);
            std::fflush(stdout);
            readback->Unmap(0, &none);
            if (center != probe_color(frame) || corner != (frame & 1 ? 0xffff0000 : 0xff000000)) return 7;
        }
    }
    std::puts("READY_D3D12_PRESENT=120");
    CloseHandle(complete);
    fence->Release();
    list->Release();
    pool->Release();
#ifdef READY_CONSTANTS
    upload->Unmap(0, nullptr);
    upload->Release();
#endif
    readback->Release();
    pipeline->Release();
    root->Release();
    for (auto *buffer : buffers) buffer->Release();
    heap->Release();
    chain->Release();
    queue->Release();
    device->Release();
    adapter->Release();
    factory->Release();
    DestroyWindow(window);
    return 0;
}
