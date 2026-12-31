// SPDX-License-Identifier: GPL-3.0-only
/* XInput for Ready's Linux x86-64 Wine: the pads straight from memory.
 *
 * Ready's input socket keeps the newest state of each pad in a page beside it
 * (Sources/ReadyInput/include/ready_input_direct.h), /run/obelisk/pads in the guest,
 * which the guest sees read-only. This library maps that page: XInputGetState is a read
 * of memory, without the socket, winebus, hidclass, wineserver and the thread of Wine's
 * XInput. Everything else (rumble, the guide button wait, audio) goes to Wine's own
 * XInput, as xinputuap.dll (Wine builds it from the same source under its own name): its
 * pads are the same ones, through the socket. Without the page every call goes there,
 * so the game gets what it got before.
 *
 * One source for every name a game may load (xinput1_1 to 1_4, 9_1_0). The libraries
 * are marked as Wine builtins (build.py) so that load order "b" puts them ahead of a
 * copy of Microsoft's in the game's folder. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>
#include "ready_input_direct.h"

#define GUIDE 0x0400

static const struct ready_direct_page *page;
static HMODULE wine; /* Wine's XInput, loaded on the first call that needs it */
static INIT_ONCE mapped = INIT_ONCE_STATIC_INIT, loaded = INIT_ONCE_STATIC_INIT;
static volatile LONG disabled; /* XInputEnable(FALSE) */

static BOOL CALLBACK map_page(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    WCHAR path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"READY_XINPUT_PAGE", path, MAX_PATH);
    if (!n || n >= MAX_PATH) lstrcpyW(path, L"Z:\\run\\obelisk\\" TEXT(READY_DIRECT_NAME));
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return TRUE;
    HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, READY_DIRECT_BYTES, NULL);
    CloseHandle(file);
    if (!mapping) return TRUE;
    const struct ready_direct_page *view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, READY_DIRECT_BYTES);
    CloseHandle(mapping);
    if (!view) return TRUE;
    if (ready_direct_load(&view->magic) != READY_DIRECT_MAGIC || view->version != READY_DIRECT_VERSION ||
        view->bytes != READY_DIRECT_BYTES) {
        UnmapViewOfFile(view);
        return TRUE;
    }
    page = view;
    return TRUE;
}

static const struct ready_direct_page *pads(void)
{
    InitOnceExecuteOnce(&mapped, map_page, NULL, NULL);
    return page;
}

static BOOL CALLBACK load_wine(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    wine = LoadLibraryW(L"xinputuap.dll");
    return TRUE;
}

static FARPROC wine_function(const char *name)
{
    InitOnceExecuteOnce(&loaded, load_wine, NULL, NULL);
    return wine ? GetProcAddress(wine, name) : NULL;
}

#define WINE(type, name, params, ...) do { \
        type (WINAPI *call) params = (type (WINAPI *) params)(void *)wine_function(name); \
        if (call) return call(__VA_ARGS__); \
    } while (0)

static DWORD get_state(DWORD index, XINPUT_STATE *state, BOOL guide)
{
    struct ready_direct_pad pad;
    if (!state || index >= XUSER_MAX_COUNT) return ERROR_BAD_ARGUMENTS;
    const struct ready_direct_page *p = pads();
    if (!p) {
        WINE(DWORD, "XInputGetState", (DWORD, XINPUT_STATE *), index, state);
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (index >= READY_DIRECT_PADS || !ready_direct_read(&p->pads[index], &pad) || !pad.connected)
        return ERROR_DEVICE_NOT_CONNECTED;
    state->dwPacketNumber = pad.packet;
    if (disabled) { ZeroMemory(&state->Gamepad, sizeof(state->Gamepad)); return ERROR_SUCCESS; }
    state->Gamepad.wButtons = guide ? pad.buttons : (WORD)(pad.buttons & ~GUIDE);
    state->Gamepad.bLeftTrigger = pad.left_trigger;
    state->Gamepad.bRightTrigger = pad.right_trigger;
    state->Gamepad.sThumbLX = pad.lx;
    state->Gamepad.sThumbLY = pad.ly;
    state->Gamepad.sThumbRX = pad.rx;
    state->Gamepad.sThumbRY = pad.ry;
    return ERROR_SUCCESS;
}

DWORD WINAPI XInputGetState(DWORD index, XINPUT_STATE *state) { return get_state(index, state, FALSE); }
DWORD WINAPI XInputGetStateEx(DWORD index, XINPUT_STATE *state) { return get_state(index, state, TRUE); }

DWORD WINAPI XInputSetState(DWORD index, XINPUT_VIBRATION *vibration)
{
    WINE(DWORD, "XInputSetState", (DWORD, XINPUT_VIBRATION *), index, vibration);
    return ERROR_DEVICE_NOT_CONNECTED;
}

void WINAPI XInputEnable(BOOL enable)
{
    disabled = !enable;
    void (WINAPI *call)(BOOL) = (void (WINAPI *)(BOOL))(void *)wine_function("XInputEnable");
    if (call) call(enable);
}

static void fill_caps(XINPUT_CAPABILITIES *caps)
{
    ZeroMemory(caps, sizeof(*caps));
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xf3ff;
    caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 0xff;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = (SHORT)0xffc0;
    caps->Vibration.wLeftMotorSpeed = caps->Vibration.wRightMotorSpeed = 0xffff;
}

/* Whether the page has the pad. */
static DWORD connected(DWORD index)
{
    struct ready_direct_pad pad;
    if (index >= XUSER_MAX_COUNT) return ERROR_BAD_ARGUMENTS;
    const struct ready_direct_page *p = pads();
    if (!p || index >= READY_DIRECT_PADS || !ready_direct_read(&p->pads[index], &pad) || !pad.connected)
        return ERROR_DEVICE_NOT_CONNECTED;
    return ERROR_SUCCESS;
}

DWORD WINAPI XInputGetCapabilities(DWORD index, DWORD flags, XINPUT_CAPABILITIES *caps)
{
    if (!pads()) WINE(DWORD, "XInputGetCapabilities", (DWORD, DWORD, XINPUT_CAPABILITIES *), index, flags, caps);
    if (!caps || (flags & ~XINPUT_FLAG_GAMEPAD)) return ERROR_BAD_ARGUMENTS;
    DWORD status = connected(index);
    if (status) return status;
    fill_caps(caps);
    return ERROR_SUCCESS;
}

DWORD WINAPI XInputGetCapabilitiesEx(DWORD type, DWORD index, DWORD flags, XINPUT_CAPABILITIES_EX *caps)
{
    if (!pads()) return ERROR_DEVICE_NOT_CONNECTED;
    if (!caps || type != 1 || (flags & ~XINPUT_FLAG_GAMEPAD)) return ERROR_BAD_ARGUMENTS;
    DWORD status = connected(index);
    if (status) return status;
    ZeroMemory(caps, sizeof(*caps));
    fill_caps(&caps->Capabilities);
    caps->VendorId = 0x045e;
    caps->ProductId = 0x028e;
    caps->VersionNumber = 0x0114;
    return ERROR_SUCCESS;
}

DWORD WINAPI XInputGetBatteryInformation(DWORD index, BYTE type, XINPUT_BATTERY_INFORMATION *battery)
{
    struct ready_direct_pad pad;
    const struct ready_direct_page *p = pads();
    if (!p) WINE(DWORD, "XInputGetBatteryInformation", (DWORD, BYTE, XINPUT_BATTERY_INFORMATION *), index, type, battery);
    if (!battery) return ERROR_BAD_ARGUMENTS;
    DWORD status = connected(index);
    if (status) return status;
    ready_direct_read(&p->pads[index], &pad);
    if (type != BATTERY_DEVTYPE_GAMEPAD) {
        battery->BatteryType = BATTERY_TYPE_DISCONNECTED;
        battery->BatteryLevel = BATTERY_LEVEL_EMPTY;
    } else if (pad.battery == 255 || pad.charging) {
        battery->BatteryType = BATTERY_TYPE_WIRED;
        battery->BatteryLevel = BATTERY_LEVEL_FULL;
    } else {
        battery->BatteryType = BATTERY_TYPE_NIMH;
        battery->BatteryLevel = pad.battery >= 70 ? BATTERY_LEVEL_FULL : pad.battery >= 40 ? BATTERY_LEVEL_MEDIUM
                              : pad.battery >= 10 ? BATTERY_LEVEL_LOW : BATTERY_LEVEL_EMPTY;
    }
    return ERROR_SUCCESS;
}

DWORD WINAPI XInputGetKeystroke(DWORD index, DWORD reserved, XINPUT_KEYSTROKE *keystroke)
{
    WINE(DWORD, "XInputGetKeystroke", (DWORD, DWORD, XINPUT_KEYSTROKE *), index, reserved, keystroke);
    return ERROR_EMPTY;
}

DWORD WINAPI XInputGetDSoundAudioDeviceGuids(DWORD index, GUID *render, GUID *capture)
{
    if (!render || !capture) return ERROR_BAD_ARGUMENTS;
    DWORD status = pads() ? connected(index) : ERROR_DEVICE_NOT_CONNECTED;
    if (status) return status;
    ZeroMemory(render, sizeof(*render));
    ZeroMemory(capture, sizeof(*capture));
    return ERROR_SUCCESS;
}

DWORD WINAPI XInputGetAudioDeviceIds(DWORD index, WCHAR *render, UINT *render_count, WCHAR *capture, UINT *capture_count)
{
    WINE(DWORD, "XInputGetAudioDeviceIds", (DWORD, WCHAR *, UINT *, WCHAR *, UINT *), index, render, render_count, capture, capture_count);
    return ERROR_DEVICE_NOT_CONNECTED;
}

DWORD WINAPI XInputWaitForGuideButton(DWORD index, DWORD flag, void *listen)
{
    (void)index; (void)flag; (void)listen;
    return ERROR_NOT_SUPPORTED;
}
DWORD WINAPI XInputCancelGuideButtonWait(DWORD index)
{
    (void)index;
    return ERROR_NOT_SUPPORTED;
}
DWORD WINAPI XInputPowerOffController(DWORD index)
{
    (void)index;
    return ERROR_NOT_SUPPORTED;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
