/* SPDX-License-Identifier: MIT
 * amdxc64.dll for Direct3D 12 on vkd3d-proton with an AMD GPU.
 *
 * On Windows amdxc64.dll is AMD's D3D12 driver; AMD's SDKs find their driver interfaces with
 * GetModuleHandle("amdxc64.dll") + AmdExtD3DCreateInterface(device, riid, out). vkd3d-proton
 * loads this DLL itself when it creates a device on an AMD GPU (d3d12_device_init_vendor_hacks)
 * and implements the interfaces on its device. Only Anti-Lag 2 (IAmdExtAntiLagApi, which
 * vkd3d-proton backs with VK_AMD_anti_lag) is handed out: every other driver interface answers
 * E_NOINTERFACE, which is what games and AMD's SDKs saw before (no amdxc64.dll at all). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>

static const GUID IID_IAmdExtAntiLagApi = {0x44085fbe, 0xe839, 0x40c5, {0xbf, 0x38, 0x0e, 0xbc, 0x5a, 0xb4, 0xd0, 0xa6}};

__declspec(dllexport) HRESULT __cdecl AmdExtD3DCreateInterface(IUnknown *outer, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!outer || !riid) return E_INVALIDARG;
    if (!IsEqualGUID(riid, &IID_IAmdExtAntiLagApi)) return E_NOINTERFACE;
    /* vkd3d-proton's device answers it only when the Vulkan driver has VK_AMD_anti_lag. */
    return outer->lpVtbl->QueryInterface(outer, riid, out);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
