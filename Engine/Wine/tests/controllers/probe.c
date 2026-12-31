// SPDX-License-Identifier: GPL-3.0-only
/* What a Windows program sees of Ready's virtual controllers.
 *
 * aarch64-w64-mingw32-clang -O2 probe.c -o probe.exe \
 *     -lhid -lsetupapi -ldinput8 -ldxguid -lole32 -luser32 -lwinmm
 * (also arm64ec-, x86_64- and i686-w64-mingw32-clang)
 *
 * probe list
 * probe xinput INDEX SECONDS [poll_us]   states, edges, latency of stamped reports
 * probe keystroke INDEX SECONDS
 * probe rumble INDEX LOW HIGH
 * probe enable INDEX
 * probe echo INDEX SECONDS               answers every press with rumble, for the feeder's "echo"
 * probe wineecho INDEX SECONDS           the same through Wine's xinputuap.dll
 * probe pageecho INDEX SECONDS           answers in Z:\\home\\echo instead, for the feeder's "echofile"
 * probe cost INDEX                       time of one XInputGetState
 * probe hid VID PID SECONDS              same through ReadFile on the HID device
 * probe feature VID PID
 * probe output VID PID                   DualShock 4 or DualSense output report
 * probe dinput SECONDS
 * probe raw SECONDS
 * probe hidecho VID PID SECONDS         answers every change read through ReadFile, WM_INPUT or
 * probe rawecho VID PID SECONDS         DirectInput with rumble (Sony: output report, else XInput),
 * probe dinputecho VID PID SECONDS      for the feeder's "echo"
 * probe churn SECONDS                    opens, reads and writes whatever pad is there, again and again
 * probe rejoin VID PID SECONDS           reads the pad and opens it again each time it comes back
 * probe dinputrejoin VID PID SECONDS     one DirectInput device, acquired again after each loss
 * probe watch SECONDS                    arrivals and removals
 */
#define COBJMACROS
#define DIRECTINPUT_VERSION 0x0800
#define _WIN32_WINNT 0x0a00
#include <windows.h>
#include <initguid.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidclass.h>
#include <dinput.h>
#include <dbt.h>
#include <xinput.h>
#include <mmsystem.h>
#include <stdint.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>

static DWORD (WINAPI *get_state)(DWORD, XINPUT_STATE *);
static DWORD (WINAPI *get_state_ex)(DWORD, XINPUT_STATE *);
static DWORD (WINAPI *set_state)(DWORD, XINPUT_VIBRATION *);
static DWORD (WINAPI *get_caps)(DWORD, DWORD, XINPUT_CAPABILITIES *);
static DWORD (WINAPI *get_battery)(DWORD, BYTE, XINPUT_BATTERY_INFORMATION *);
static DWORD (WINAPI *get_keystroke)(DWORD, DWORD, XINPUT_KEYSTROKE *);
static void (WINAPI *enable)(BOOL);

/* Tells run.py that the probe has what it watches open. */
static void ready(void)
{
    printf("ready\n");
    fflush(stdout);
}

static void load_xinput(void)
{
    const char *name = getenv("PROBE_XINPUT");
    HMODULE module = LoadLibraryA(name ? name : "xinput1_4.dll");
    if (!module) { printf("no xinput, error %lu\n", GetLastError()); exit(1); }
    get_state = (void *)GetProcAddress(module, "XInputGetState");
    get_state_ex = (void *)GetProcAddress(module, (char *)100);
    set_state = (void *)GetProcAddress(module, "XInputSetState");
    get_caps = (void *)GetProcAddress(module, "XInputGetCapabilities");
    get_battery = (void *)GetProcAddress(module, "XInputGetBatteryInformation");
    get_keystroke = (void *)GetProcAddress(module, "XInputGetKeystroke");
    enable = (void *)GetProcAddress(module, "XInputEnable");
}

/* The feeder stamps reports with Apple's fixed 24 MHz counter. Only ARM code can read it. */
static uint64_t counter(void)
{
#if defined(__aarch64__) || defined(__arm64ec__)
    uint64_t value;
    __asm__ volatile("mrs %0, s3_4_c15_c10_6" : "=r"(value));
    return value;
#else
    return 0;
#endif
}

static float latencies[200000];
static unsigned latency_count;

static void add_latency(uint64_t stamp)
{
    const uint64_t now = counter();
    const double us = (double)(int64_t)(now - stamp) / 24;
    if (!now || !(stamp >> 32) || us < 0 || us > 1e6) return;
    if (latency_count < ARRAYSIZE(latencies)) latencies[latency_count++] = us;
}

static int compare(const void *a, const void *b)
{
    return *(const float *)a < *(const float *)b ? -1 : *(const float *)a > *(const float *)b;
}

static void print_latency(const char *what)
{
    if (!latency_count) return;
    qsort(latencies, latency_count, sizeof(*latencies), compare);
    printf("latency %s: n=%u p50=%.1f p90=%.1f p99=%.1f max=%.1f us\n", what, latency_count,
           latencies[latency_count / 2], latencies[latency_count * 9 / 10],
           latencies[latency_count * 99 / 100], latencies[latency_count - 1]);
}

static HANDLE open_hid(const wchar_t *path, DWORD access, DWORD flags)
{
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, flags, NULL);
}

/* Calls back for every present HID device, stops when the callback returns TRUE. */
static BOOL each_hid(BOOL (*callback)(const wchar_t *, void *), void *context)
{
    union { SP_DEVICE_INTERFACE_DETAIL_DATA_W detail; BYTE bytes[2048]; } buffer;
    SP_DEVICE_INTERFACE_DATA iface = {sizeof(iface)};
    BOOL found = FALSE;
    HDEVINFO set;
    GUID guid;

    HidD_GetHidGuid(&guid);
    set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &iface); i++) {
        buffer.detail.cbSize = sizeof(buffer.detail);
        if (SetupDiGetDeviceInterfaceDetailW(set, &iface, &buffer.detail, sizeof(buffer), NULL, NULL))
            found = callback(buffer.detail.DevicePath, context);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

static BOOL print_hid(const wchar_t *path, void *context)
{
    HANDLE device = open_hid(path, 0, 0);
    HIDD_ATTRIBUTES attributes = {sizeof(attributes)};
    wchar_t product[128] = L"", maker[128] = L"", serial[128] = L"";
    PHIDP_PREPARSED_DATA preparsed;
    HIDP_CAPS caps = {0};

    if (device == INVALID_HANDLE_VALUE) { printf("hid %ls: cannot open\n", path); return FALSE; }
    HidD_GetAttributes(device, &attributes);
    HidD_GetProductString(device, product, sizeof(product));
    HidD_GetManufacturerString(device, maker, sizeof(maker));
    HidD_GetSerialNumberString(device, serial, sizeof(serial));
    if (HidD_GetPreparsedData(device, &preparsed)) {
        HidP_GetCaps(preparsed, &caps);
        HidD_FreePreparsedData(preparsed);
    }
    printf("hid %04x:%04x v%04x usage %02x:%02x in %u out %u feature %u \"%ls\" by \"%ls\" serial \"%ls\"\n    %ls\n",
           attributes.VendorID, attributes.ProductID, attributes.VersionNumber, caps.UsagePage, caps.Usage,
           caps.InputReportByteLength, caps.OutputReportByteLength, caps.FeatureReportByteLength,
           product, maker, serial, path);
    CloseHandle(device);
    return FALSE;
}

static BOOL CALLBACK print_dinput(const DIDEVICEINSTANCEW *instance, void *context)
{
    printf("dinput %08lx type %08lx \"%ls\"\n", instance->guidProduct.Data1, instance->dwDevType, instance->tszProductName);
    return DIENUM_CONTINUE;
}

static void list_xinput(void)
{
    for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE state;
        XINPUT_CAPABILITIES caps;
        XINPUT_BATTERY_INFORMATION battery = {0};
        DWORD ret = get_state(i, &state);
        if (ret) { printf("xinput %lu: error %lu\n", i, ret); continue; }
        ret = get_caps(i, 0, &caps);
        printf("xinput %lu: packet %lu buttons %04x lt %u rt %u l %d,%d r %d,%d caps ret %lu type %u sub %u flags %x buttons %04x",
               i, state.dwPacketNumber, state.Gamepad.wButtons, state.Gamepad.bLeftTrigger, state.Gamepad.bRightTrigger,
               state.Gamepad.sThumbLX, state.Gamepad.sThumbLY, state.Gamepad.sThumbRX, state.Gamepad.sThumbRY,
               ret, caps.Type, caps.SubType, caps.Flags, caps.Gamepad.wButtons);
        ret = get_battery(i, BATTERY_DEVTYPE_GAMEPAD, &battery);
        printf(" battery ret %lu type %u level %u\n", ret, battery.BatteryType, battery.BatteryLevel);
    }
}

static void list(void)
{
    RAWINPUTDEVICELIST devices[64];
    UINT count = ARRAYSIZE(devices);
    IDirectInput8W *dinput;
    JOYCAPSW joy;

    list_xinput();
    each_hid(print_hid, NULL);
    if (SUCCEEDED(DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void **)&dinput, NULL)))
        IDirectInput8_EnumDevices(dinput, DI8DEVCLASS_GAMECTRL, print_dinput, NULL, DIEDFL_ATTACHEDONLY);
    count = GetRawInputDeviceList(devices, &count, sizeof(*devices));
    for (UINT i = 0; i != ~0u && i < count; i++) {
        RID_DEVICE_INFO info = {.cbSize = sizeof(info)};
        UINT size = sizeof(info);
        if (devices[i].dwType != RIM_TYPEHID) continue;
        GetRawInputDeviceInfoW(devices[i].hDevice, RIDI_DEVICEINFO, &info, &size);
        printf("raw %04lx:%04lx usage %02x:%02x\n", info.hid.dwVendorId, info.hid.dwProductId, info.hid.usUsagePage, info.hid.usUsage);
    }
    for (UINT i = 0; i < joyGetNumDevs(); i++)
        if (!joyGetDevCapsW(i, &joy, sizeof(joy))) {
            JOYINFOEX state = {.dwSize = sizeof(state), .dwFlags = JOY_RETURNALL};
            if (!joyGetPosEx(i, &state)) printf("winmm %u: %04x:%04x \"%ls\"\n", i, joy.wMid, joy.wPid, joy.szPname);
        }
}

static unsigned bits(unsigned value) { return __builtin_popcount(value); }

static void xinput(DWORD index, double seconds, unsigned poll_us)
{
    XINPUT_STATE state, last = {0};
    unsigned edges = 0, packets = 0, same = 0, calls = 0;
    const DWORD end = GetTickCount() + seconds * 1000;
    LARGE_INTEGER frequency, start, now;

    QueryPerformanceFrequency(&frequency);
    while (GetTickCount() < end) {
        DWORD ret = (get_state_ex ? get_state_ex : get_state)(index, &state);
        calls++;
        if (ret) { last.dwPacketNumber = 0; Sleep(1); continue; }
        if (state.dwPacketNumber != last.dwPacketNumber) {
            uint64_t stamp;
            memcpy(&stamp, &state.Gamepad.sThumbLX, 8);
            add_latency(stamp);
            packets++;
            if (!memcmp(&state.Gamepad, &last.Gamepad, sizeof(state.Gamepad))) same++;
            edges += bits((state.Gamepad.wButtons ^ last.Gamepad.wButtons) & 0xffff);
            last = state;
        }
        if (poll_us) {
            QueryPerformanceCounter(&start);
            do QueryPerformanceCounter(&now);
            while ((now.QuadPart - start.QuadPart) * 1000000 / frequency.QuadPart < poll_us);
        }
    }
    printf("xinput %lu: %u calls, %u packets, %u packets without a change, %u edges, buttons %04x lt %u rt %u l %d,%d r %d,%d\n",
           index, calls, packets, same, edges, last.Gamepad.wButtons, last.Gamepad.bLeftTrigger, last.Gamepad.bRightTrigger,
           last.Gamepad.sThumbLX, last.Gamepad.sThumbLY, last.Gamepad.sThumbRX, last.Gamepad.sThumbRY);
    print_latency("publish->XInputGetState");
}

/* Answers every change of the buttons by counting in a file the feeder maps: no way back through Wine. */
static void page_echo(DWORD index, double seconds)
{
    const DWORD end = GetTickCount() + seconds * 1000;
    HANDLE file = CreateFileW(L"Z:\\home\\echo", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    HANDLE mapping = file == INVALID_HANDLE_VALUE ? NULL : CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, 16384, NULL);
    /* 16 KiB: the host's page, which Wine's guest maps in */
    volatile LONG *answer = mapping ? MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 16384) : NULL;
    XINPUT_STATE state;
    WORD last = 0;
    unsigned answers = 0;

    if (!answer) { printf("no echo file, error %lu\n", GetLastError()); return; }
    while (GetTickCount() < end) {
        if (get_state(index, &state) || state.Gamepad.wButtons == last) continue;
        last = state.Gamepad.wButtons;
        InterlockedIncrement(answer);
        answers++;
    }
    printf("echo: %u answers\n", answers);
}

static void cost(DWORD index)
{
    LARGE_INTEGER frequency, start, end;
    XINPUT_STATE state;

    QueryPerformanceFrequency(&frequency);
    for (int round = 0; round < 3; round++) {
        QueryPerformanceCounter(&start);
        for (int i = 0; i < 200000; i++) get_state(index, &state);
        QueryPerformanceCounter(&end);
        printf("XInputGetState: %.0f ns\n", (end.QuadPart - start.QuadPart) * 1e9 / frequency.QuadPart / 200000);
    }
}

static void echo(DWORD index, double seconds)
{
    const DWORD end = GetTickCount() + seconds * 1000;
    XINPUT_VIBRATION vibration = {0};
    XINPUT_STATE state;
    WORD last = 0;
    unsigned answers = 0;

    while (GetTickCount() < end) {
        if (get_state(index, &state) || state.Gamepad.wButtons == last) continue;
        last = state.Gamepad.wButtons;
        vibration.wLeftMotorSpeed = ++answers & 1 ? 0x100 : 0;
        set_state(index, &vibration);
    }
    printf("echo: %u answers\n", answers);
}

struct match { USHORT vid, pid; HANDLE device; DWORD in, out; wchar_t path[512]; };
static const wchar_t *match_path; /* "hidx": the device whose path has this, lower case */

static BOOL match_hid(const wchar_t *path, void *context)
{
    struct match *match = context;
    HIDD_ATTRIBUTES attributes = {sizeof(attributes)};
    HANDLE device;
    PHIDP_PREPARSED_DATA preparsed;
    HIDP_CAPS caps;
    wchar_t xi[512];

    if (match_path) { /* XInput's hidden device beside the "&IG_" one, as dinput opens it */
        wchar_t *ig;
        wcsncpy(xi, path, 511);
        xi[511] = 0;
        if (!(ig = wcsstr(xi, L"&ig_")) && !(ig = wcsstr(xi, L"&IG_"))) return FALSE;
        memcpy(ig, ig[1] == 'i' ? L"&xi_" : L"&XI_", 4 * sizeof(wchar_t));
        path = xi;
    }
    device = open_hid(path, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
    if (device == INVALID_HANDLE_VALUE) return FALSE;
    if (HidD_GetAttributes(device, &attributes) && attributes.VendorID == match->vid &&
        attributes.ProductID == match->pid && HidD_GetPreparsedData(device, &preparsed)) {
        HidP_GetCaps(preparsed, &caps);
        HidD_FreePreparsedData(preparsed);
        match->device = device;
        wcsncpy(match->path, path, 511);
        match->in = caps.InputReportByteLength;
        match->out = caps.OutputReportByteLength;
        return TRUE;
    }
    CloseHandle(device);
    return FALSE;
}

static struct match find(USHORT vid, USHORT pid)
{
    struct match match = {vid, pid};
    if (!each_hid(match_hid, &match)) { ready(); printf("no hid device %04x:%04x\n", vid, pid); exit(1); }
    return match;
}

/* No button pressed: the hat of a Sony pad rests at 8. */
static unsigned released(USHORT pid) { return pid == 0x0ce6 || pid == 0x09cc ? 8 : 0; }

/* The position of the buttons and of the feeder's stamp in each report. */
static void parse(USHORT pid, const BYTE *report, unsigned *buttons, uint64_t *stamp)
{
    BYTE axes[8];
    *stamp = 0;
    if (pid == 0x0ce6) { *buttons = report[8] | report[9] << 8 | report[10] << 16; memcpy(stamp, report + 16, 8); }
    else if (pid == 0x09cc) { *buttons = report[5] | report[6] << 8 | (report[7] & 3) << 16; memcpy(stamp, report + 13, 8); }
    else { /* the Xbox gamepad of Windows: unsigned axes, y down */
        *buttons = report[11] | report[12] << 8;
        for (int i = 0; i < 4; i++) {
            USHORT value;
            memcpy(&value, report + 1 + 2 * i, 2);
            value = i & 1 ? (USHORT)(32767 - value) : (USHORT)(value - 32768);
            memcpy(axes + 2 * i, &value, 2);
        }
        memcpy(stamp, axes, 8);
    }
}

/* The answer of the echo modes: the motors on and off, the way a game would set them. */
static struct match echo_device;
static unsigned echo_answers;
static volatile LONG *echo_page; /* input only: answer in Z:\\home\\echo, which the feeder maps */

static void map_echo_page(void)
{
    HANDLE file = CreateFileW(L"Z:\\home\\echo", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    HANDLE mapping = file == INVALID_HANDLE_VALUE ? NULL : CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, 16384, NULL);
    echo_page = mapping ? MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 16384) : NULL;
    if (!echo_page) { printf("no echo file, error %lu\n", GetLastError()); exit(1); }
}

static void echo_answer(void)
{
    BYTE report[64] = {0};
    OVERLAPPED overlapped = {0};
    DWORD written;
    BYTE motor = ++echo_answers & 1 ? 0x40 : 0;

    if (echo_page) { InterlockedIncrement(echo_page); return; }

    if (echo_device.pid != 0x0ce6 && echo_device.pid != 0x09cc) {
        XINPUT_VIBRATION vibration = {motor << 8, 0};
        set_state(0, &vibration);
        return;
    }
    if (echo_device.pid == 0x0ce6) { report[0] = 0x02; report[1] = 0x01; report[4] = motor; }
    else { report[0] = 0x05; report[1] = 0x01; report[5] = motor; }
    if (!overlapped.hEvent) overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (WriteFile(echo_device.device, report, echo_device.out, NULL, &overlapped) || GetLastError() == ERROR_IO_PENDING)
        GetOverlappedResult(echo_device.device, &overlapped, &written, TRUE);
    CloseHandle(overlapped.hEvent);
}

static void hid(USHORT vid, USHORT pid, double seconds, BOOL answer)
{
    struct match match = find(vid, pid);
    OVERLAPPED overlapped = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)};
    const DWORD end = GetTickCount() + seconds * 1000;
    unsigned reports = 0, edges = 0, last = released(pid), buttons;

    if (answer) echo_device = match;
    BYTE report[1024];
    uint64_t stamp, last_stamp = 0;
    BOOL started = FALSE;
    DWORD size;

    HidD_SetNumInputBuffers(match.device, 64);
    for (;;) {
        DWORD now = GetTickCount();
        if (now >= end) break;
        ResetEvent(overlapped.hEvent);
        if (!ReadFile(match.device, report, match.in, NULL, &overlapped) && GetLastError() != ERROR_IO_PENDING) {
            printf("hid read failed, error %lu\n", GetLastError());
            break;
        }
        if (!started) ready();
        started = TRUE;
        if (WaitForSingleObject(overlapped.hEvent, end - now)) { CancelIo(match.device); break; }
        if (!GetOverlappedResult(match.device, &overlapped, &size, TRUE)) {
            printf("hid device gone, error %lu\n", GetLastError());
            break;
        }
        parse(pid, report, &buttons, &stamp);
        if (stamp != last_stamp) add_latency(stamp);
        last_stamp = stamp;
        edges += bits(buttons ^ last);
        if (answer && buttons != last) echo_answer();
        last = buttons;
        reports++;
    }
    if (answer) printf("echo: %u answers\n", echo_answers);
    printf("hid %04x:%04x: %u reports, %u edges, buttons %06x\n", vid, pid, reports, edges, last);
    if (reports) {
        printf("last report");
        for (unsigned i = 0; i < match.in; i++) printf(" %02x", report[i]);
        printf("\n");
    }
    print_latency("publish->HID ReadFile");
}

/* As a game keeps its pad: reads it, and when it is gone looks for it again until it is back,
 * opens it anew and reads on. Prints the reports read through each handle. */
static void rejoin(USHORT vid, USHORT pid, double seconds)
{
    OVERLAPPED overlapped = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)};
    const DWORD end = GetTickCount() + seconds * 1000;
    struct match match = {0};
    unsigned opens = 0, reports = 0;
    BOOL pending = FALSE;
    BYTE report[1024];
    DWORD size;

    printf("rejoin %04x:%04x:", vid, pid);
    while (GetTickCount() < end) {
        if (!match.device) {
            match = (struct match){vid, pid};
            if (!each_hid(match_hid, &match)) { match.device = NULL; Sleep(50); continue; }
            opens++;
            reports = 0;
            pending = FALSE;
        }
        if (!pending) {
            ResetEvent(overlapped.hEvent);
            if (!ReadFile(match.device, report, match.in, NULL, &overlapped) && GetLastError() != ERROR_IO_PENDING) {
                printf(" [%u reports, read error %lu]", reports, GetLastError());
                CloseHandle(match.device);
                match.device = NULL;
                continue;
            }
            pending = TRUE;
        }
        if (WaitForSingleObject(overlapped.hEvent, 100)) continue;
        pending = FALSE;
        if (!GetOverlappedResult(match.device, &overlapped, &size, TRUE)) {
            printf(" [%u reports, gone error %lu]", reports, GetLastError());
            CloseHandle(match.device);
            match.device = NULL;
            continue;
        }
        reports++;
    }
    if (match.device) {
        if (pending) { CancelIo(match.device); GetOverlappedResult(match.device, &overlapped, &size, TRUE); }
        printf(" [%u reports, open]", reports);
        CloseHandle(match.device);
    }
    printf("\nrejoin opens %u last %u\n", opens, match.device ? reports : 0);
}

/* What ReadFile does around the reads themselves: errors, cancellation, closing, synchronous handles,
 * APCs, the input buffer count, completion ports and removal. Compare with and without the fast path. */
static DWORD apc_bytes, apc_error;
static BOOL apc_called;
static void CALLBACK read_apc(DWORD error, DWORD bytes, OVERLAPPED *overlapped)
{
    apc_called = TRUE;
    apc_error = error;
    apc_bytes = bytes;
}

static void pending_read(HANDLE h, BYTE *buf, DWORD len, OVERLAPPED *ov, const char *what)
{
    ResetEvent(ov->hEvent);
    if (ReadFile(h, buf, len, NULL, ov)) printf("%s: completed at once\n", what);
    else if (GetLastError() != ERROR_IO_PENDING) printf("%s: error %lu\n", what, GetLastError());
}

static void hid_semantics(USHORT vid, USHORT pid)
{
    struct match m = find(vid, pid);
    HANDLE h = m.device, h2, h3, h4, port;
    OVERLAPPED ov = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)}, ov2 = {0};
    BYTE buf[1024];
    DWORD n = 0, err;
    ULONG_PTR key = 0;
    OVERLAPPED *pov;
    BOOL r;
    unsigned count = 0;

    /* before the feeder starts its pulses */
    ResetEvent(ov.hEvent);
    r = ReadFile(h, buf, m.in - 1, NULL, &ov);
    err = GetLastError();
    if (!r && err == ERROR_IO_PENDING) { r = GetOverlappedResult(h, &ov, &n, TRUE); err = GetLastError(); }
    ready();
    printf("small buffer: %d error %lu\n", r, r ? 0 : err);

    pending_read(h, buf, m.in, &ov, "cancelex");
    r = CancelIoEx(h, &ov);
    printf("cancelex: CancelIoEx %d", r);
    r = GetOverlappedResult(h, &ov, &n, TRUE);
    printf(" result %d error %lu bytes %lu event %lu\n", r, r ? 0 : GetLastError(), n, WaitForSingleObject(ov.hEvent, 0));

    pending_read(h, buf, m.in, &ov, "cancelio");
    r = CancelIo(h);
    printf("cancelio: CancelIo %d", r);
    r = GetOverlappedResult(h, &ov, &n, TRUE);
    printf(" result %d error %lu\n", r, r ? 0 : GetLastError());
    printf("cancel nothing: CancelIoEx %d error %lu\n", CancelIoEx(h, NULL), GetLastError());

    h2 = open_hid(m.path, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
    pending_read(h2, buf, m.in, &ov, "close");
    CloseHandle(h2);
    err = WaitForSingleObject(ov.hEvent, 1000);
    printf("close: wait %lu status %#lx\n", err, (DWORD)ov.Internal);
    fflush(stdout);

    /* the feeder's pulses arrive from here on */
    h3 = open_hid(m.path, GENERIC_READ | GENERIC_WRITE, 0);
    r = ReadFile(h3, buf, m.in, &n, NULL);
    printf("synchronous: %d bytes %lu\n", r, n);
    CloseHandle(h3);

    ov2.hEvent = NULL;
    apc_called = FALSE;
    r = ReadFileEx(h, buf, m.in, &ov2, read_apc);
    for (int i = 0; i < 20 && !apc_called; i++) SleepEx(100, TRUE);
    printf("apc: ReadFileEx %d called %d error %lu bytes %lu\n", r, apc_called, apc_error, apc_bytes);

    HidD_SetNumInputBuffers(h, 3);
    Sleep(1500);
    for (;;)
    {
        ResetEvent(ov.hEvent);
        if (ReadFile(h, buf, m.in, NULL, &ov)) { count++; continue; }
        if (GetLastError() != ERROR_IO_PENDING) break;
        if (!WaitForSingleObject(ov.hEvent, 0) && GetOverlappedResult(h, &ov, &n, FALSE)) { count++; continue; }
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &n, TRUE);
        break;
    }
    printf("3 buffers, after 1.5 s: %s\n", count == 2 ? "2 reports" : count < 2 ? "fewer than 2" : "more than 2");

    h4 = open_hid(m.path, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
    port = CreateIoCompletionPort(h4, NULL, 7, 0);
    ov2.hEvent = NULL;
    ov2.Internal = 0;
    r = ReadFile(h4, buf, m.in, NULL, &ov2);
    err = r ? 0 : GetLastError();
    r = GetQueuedCompletionStatus(port, &n, &key, &pov, 2000);
    printf("completion port: read error %lu, packet %d key %lu bytes %lu ours %d\n", err, r, (DWORD)key, n, pov == &ov2);
    CloseHandle(h4);
    CloseHandle(port);

    for (;;) /* until the feeder unplugs the pad */
    {
        pending_read(h, buf, m.in, &ov, "removal");
        err = WaitForSingleObject(ov.hEvent, 10000);
        r = GetOverlappedResult(h, &ov, &n, FALSE);
        if (err || !r) break;
    }
    printf("removal: wait %lu result %d error %lu\n", err, r, r ? 0 : GetLastError());
    ResetEvent(ov.hEvent);
    r = ReadFile(h, buf, m.in, NULL, &ov);
    err = GetLastError();
    if (!r && err == ERROR_IO_PENDING) { r = GetOverlappedResult(h, &ov, &n, TRUE); err = GetLastError(); }
    printf("read after removal: %d error %lu\n", r, r ? 0 : err);
}

static BOOL churn_hid(const wchar_t *path, void *context)
{
    unsigned *counts = context;
    OVERLAPPED overlapped = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)};
    HANDLE device = wcsstr(path, L"vid_845e") ? INVALID_HANDLE_VALUE :
                    open_hid(path, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
    BYTE report[64] = {5, 1, 0, 0, 1, 1};
    DWORD size;

    if (device != INVALID_HANDLE_VALUE) {
        counts[0]++;
        for (int i = 0; i < 30; i++) {
            ResetEvent(overlapped.hEvent);
            if (i == 2) HidD_SetOutputReport(device, report, 32);
            if (!ReadFile(device, report, sizeof(report), NULL, &overlapped) && GetLastError() != ERROR_IO_PENDING) break;
            if (WaitForSingleObject(overlapped.hEvent, 50)) CancelIo(device);
            if (!GetOverlappedResult(device, &overlapped, &size, TRUE)) break;
            counts[1]++;
        }
        CloseHandle(device);
    }
    CloseHandle(overlapped.hEvent);
    return FALSE;
}

static void churn(double seconds)
{
    const DWORD end = GetTickCount() + seconds * 1000;
    unsigned counts[2] = {0};
    while (GetTickCount() < end) {
        each_hid(churn_hid, counts);
        Sleep(1);
    }
    printf("churn: opened %u, %u reports\n", counts[0], counts[1]);
}

static void feature(USHORT vid, USHORT pid)
{
    static const BYTE dualsense[] = {0x05, 0x09, 0x20}, dualshock[] = {0x02, 0x12, 0x81, 0xa3};
    struct match match = find(vid, pid);
    const BYTE *ids = pid == 0x0ce6 ? dualsense : dualshock;
    for (int i = 0; i < (pid == 0x0ce6 ? 3 : 4); i++) {
        OVERLAPPED overlapped = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)};
        BYTE buffer[64] = {ids[i]};
        DWORD size = 0;
        if (!DeviceIoControl(match.device, IOCTL_HID_GET_FEATURE, buffer, sizeof(buffer), buffer, sizeof(buffer), NULL, &overlapped) &&
            GetLastError() != ERROR_IO_PENDING) printf("feature %02x: error %lu\n", ids[i], GetLastError());
        else if (!GetOverlappedResult(match.device, &overlapped, &size, TRUE))
            printf("feature %02x: error %lu\n", ids[i], GetLastError());
        else {
            printf("feature %02x (%lu):", ids[i], size);
            for (DWORD b = 0; b < size; b++) printf(" %02x", buffer[b]);
            printf("\n");
        }
    }
}

static void output(USHORT vid, USHORT pid)
{
    struct match match = find(vid, pid);
    BYTE report[64] = {0};
    OVERLAPPED overlapped = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)};
    DWORD written = 0;

    if (pid == 0x0ce6) {
        report[0] = 0x02;
        report[1] = 0x0f; report[2] = 0x15;
        report[3] = 0x40; report[4] = 0x80;              /* motors: right, left */
        report[9] = 1;                                   /* mute LED */
        for (int i = 0; i < 11; i++) { report[11 + i] = 0x20 + i; report[22 + i] = 0x50 + i; }
        report[44] = 0x15;
        report[45] = 0x11; report[46] = 0x22; report[47] = 0x33;
    } else {
        report[0] = 0x05; report[1] = 0x07;
        report[4] = 0x40; report[5] = 0x80;
        report[6] = 0x44; report[7] = 0x55; report[8] = 0x66;
    }
    if (!WriteFile(match.device, report, match.out, NULL, &overlapped) && GetLastError() != ERROR_IO_PENDING)
        printf("WriteFile error %lu\n", GetLastError());
    else if (!GetOverlappedResult(match.device, &overlapped, &written, TRUE)) printf("write error %lu\n", GetLastError());
    printf("wrote %lu\n", written);
    report[pid == 0x0ce6 ? 47 : 8] = 0x99;
    printf("HidD_SetOutputReport %d\n", HidD_SetOutputReport(match.device, report, match.out));
}

static IDirectInputDevice8W *device;

static BOOL CALLBACK open_dinput(const DIDEVICEINSTANCEW *instance, void *context)
{
    IDirectInput8W *dinput = context;
    printf("dinput device %08lx \"%ls\"\n", instance->guidProduct.Data1, instance->tszProductName);
    return FAILED(IDirectInput8_CreateDevice(dinput, &instance->guidInstance, &device, NULL));
}

static void dinput(double seconds, BOOL answer)
{
    const DWORD end = GetTickCount() + seconds * 1000;
    HWND window = CreateWindowW(L"static", L"probe", WS_OVERLAPPED, 0, 0, 10, 10, NULL, NULL, NULL, NULL);
    IDirectInput8W *dinput;
    DIPROPDWORD buffer = {{sizeof(buffer), sizeof(buffer.diph), 0, DIPH_DEVICE}, 1024};
    DIJOYSTATE state, last = {0};
    unsigned edges = 0, polled = 0;
    DWORD now, before = GetTickCount(), pause = 0;

    DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void **)&dinput, NULL);
    IDirectInput8_EnumDevices(dinput, DI8DEVCLASS_GAMECTRL, open_dinput, dinput, DIEDFL_ATTACHEDONLY);
    if (!device) { ready(); printf("no dinput device\n"); return; }
    IDirectInputDevice8_SetDataFormat(device, &c_dfDIJoystick);
    IDirectInputDevice8_SetProperty(device, DIPROP_BUFFERSIZE, &buffer.diph);
    IDirectInputDevice8_SetCooperativeLevel(device, window, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    IDirectInputDevice8_Acquire(device);
    ready();
    while (GetTickCount() < end) {
        IDirectInputDevice8_Poll(device);
        if (SUCCEEDED(IDirectInputDevice8_GetDeviceState(device, sizeof(state), &state)) && memcmp(&state, &last, sizeof(state))) {
            BOOL changed = FALSE;
            for (int i = 0; i < 32; i++) changed |= state.rgbButtons[i] != last.rgbButtons[i];
            for (int i = 0; i < 32; i++) polled += state.rgbButtons[i] != last.rgbButtons[i];
            last = state;
            if (answer && changed) echo_answer();
        }
        for (;;) { /* polling can miss a short press, the buffer has them all */
            DIDEVICEOBJECTDATA data[64];
            DWORD count = ARRAYSIZE(data);
            if (FAILED(IDirectInputDevice8_GetDeviceData(device, sizeof(*data), data, &count, 0)) || !count) break;
            for (DWORD i = 0; i < count; i++) edges += data[i].dwOfs >= DIJOFS_BUTTON0 && data[i].dwOfs <= DIJOFS_BUTTON31;
        }
        now = GetTickCount();
        if (now - before > pause) pause = now - before;
        before = now;
        Sleep(0);
    }
    if (answer) printf("echo: %u answers\n", echo_answers);
    printf("dinput: %u edges, %u seen by polling with a longest pause of %lu ms, last x %ld y %ld z %ld rx %ld ry %ld rz %ld pov %ld\n", edges, polled, pause, last.lX, last.lY, last.lZ,
           last.lRx, last.lRy, last.lRz, last.rgdwPOV[0]);
}

/* As a DirectInput game keeps its pad: one device object, made once. When the input is lost it
 * calls Acquire until the pad is back, which reopens the device by the path it had. */
static struct { USHORT vid, pid; } dinput_wanted;

static BOOL CALLBACK open_dinput_match(const DIDEVICEINSTANCEW *instance, void *context)
{
    if (instance->guidProduct.Data1 != MAKELONG(dinput_wanted.vid, dinput_wanted.pid)) return DIENUM_CONTINUE;
    return open_dinput(instance, context);
}

static void dinput_rejoin(USHORT vid, USHORT pid, double seconds)
{
    const DWORD end = GetTickCount() + seconds * 1000;
    HWND window = CreateWindowW(L"static", L"probe", WS_OVERLAPPED, 0, 0, 10, 10, NULL, NULL, NULL, NULL);
    DIPROPDWORD buffer = {{sizeof(buffer), sizeof(buffer.diph), 0, DIPH_DEVICE}, 1024};
    unsigned losses = 0, recoveries = 0, edges = 0;
    IDirectInput8W *dinput;
    BOOL lost = FALSE;
    HRESULT hr;

    dinput_wanted.vid = vid;
    dinput_wanted.pid = pid;
    DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void **)&dinput, NULL);
    IDirectInput8_EnumDevices(dinput, DI8DEVCLASS_GAMECTRL, open_dinput_match, dinput, DIEDFL_ATTACHEDONLY);
    if (!device) { ready(); printf("no dinput device %04x:%04x\n", vid, pid); return; }
    IDirectInputDevice8_SetDataFormat(device, &c_dfDIJoystick);
    IDirectInputDevice8_SetProperty(device, DIPROP_BUFFERSIZE, &buffer.diph);
    IDirectInputDevice8_SetCooperativeLevel(device, window, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    IDirectInputDevice8_Acquire(device);
    ready();
    while (GetTickCount() < end) {
        DIDEVICEOBJECTDATA data[64];
        DWORD count = ARRAYSIZE(data);
        if (lost) {
            if (FAILED(hr = IDirectInputDevice8_Acquire(device))) { Sleep(50); continue; }
            printf(" back");
            lost = FALSE;
            recoveries++;
            edges = 0;
        }
        IDirectInputDevice8_Poll(device);
        hr = IDirectInputDevice8_GetDeviceData(device, sizeof(*data), data, &count, 0);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
            printf(" lost %08lx", (unsigned long)hr);
            lost = TRUE;
            losses++;
            continue;
        }
        for (DWORD i = 0; SUCCEEDED(hr) && i < count; i++) edges += data[i].dwOfs >= DIJOFS_BUTTON0 && data[i].dwOfs <= DIJOFS_BUTTON31;
        Sleep(1);
    }
    printf("\ndinputrejoin %04x:%04x losses %u recoveries %u edges %u%s\n", vid, pid, losses, recoveries, edges,
           lost ? " lost" : "");
}

static unsigned raw_reports, raw_edges;

static LRESULT CALLBACK raw_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    static unsigned last = ~0u;
    if (message == WM_INPUT) {
        union { RAWINPUT raw; BYTE bytes[2048]; } buffer;
        RID_DEVICE_INFO info = {.cbSize = sizeof(info)};
        UINT size = sizeof(buffer), info_size = sizeof(info);
        unsigned buttons;
        uint64_t stamp;
        GetRawInputData((HRAWINPUT)lparam, RID_INPUT, &buffer, &size, sizeof(RAWINPUTHEADER));
        if (buffer.raw.header.dwType == RIM_TYPEHID) {
            GetRawInputDeviceInfoW(buffer.raw.header.hDevice, RIDI_DEVICEINFO, &info, &info_size);
            for (DWORD i = 0; i < buffer.raw.data.hid.dwCount; i++) {
                parse(info.hid.dwProductId, buffer.raw.data.hid.bRawData + i * buffer.raw.data.hid.dwSizeHid, &buttons, &stamp);
                add_latency(stamp);
                raw_edges += bits(buttons ^ (last == ~0u ? released(info.hid.dwProductId) : last));
                if (echo_device.device && last != ~0u && buttons != last) echo_answer();
                last = buttons;
                raw_reports++;
            }
        }
    }
    if (message == WM_DEVICECHANGE && (wparam == DBT_DEVICEARRIVAL || wparam == DBT_DEVICEREMOVECOMPLETE)) {
        DEV_BROADCAST_DEVICEINTERFACE_W *iface = (void *)lparam;
        if (iface->dbcc_devicetype == DBT_DEVTYP_DEVICEINTERFACE) {
            printf("%lu %s %ls\n", GetTickCount(), wparam == DBT_DEVICEARRIVAL ? "arrived" : "removed", iface->dbcc_name);
            fflush(stdout);
        }
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

static void messages(double seconds, BOOL raw)
{
    const DWORD end = GetTickCount() + seconds * 1000;
    WNDCLASSW class = {.lpfnWndProc = raw_proc, .lpszClassName = L"probe", .hInstance = GetModuleHandleW(NULL)};
    HWND window;
    MSG message;

    RegisterClassW(&class);
    window = CreateWindowW(L"probe", L"probe", WS_OVERLAPPED, 0, 0, 10, 10, NULL, NULL, NULL, NULL);
    if (raw) {
        RAWINPUTDEVICE devices[] = {{1, 5, RIDEV_INPUTSINK, window}, {1, 4, RIDEV_INPUTSINK, window}};
        /* Wine drops raw input of a desktop without a foreground window */
        ShowWindow(window, SW_SHOWNORMAL);
        SetForegroundWindow(window);
        if (!RegisterRawInputDevices(devices, 2, sizeof(*devices))) printf("register error %lu\n", GetLastError());
    } else {
        DEV_BROADCAST_DEVICEINTERFACE_W filter = {sizeof(filter), DBT_DEVTYP_DEVICEINTERFACE};
        HidD_GetHidGuid(&filter.dbcc_classguid);
        RegisterDeviceNotificationW(window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    ready();
    for (DWORD now; (now = GetTickCount()) < end;) {
        MsgWaitForMultipleObjects(0, NULL, FALSE, end - now, QS_ALLINPUT);
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    if (raw) printf("raw: %u reports, %u edges\n", raw_reports, raw_edges);
    print_latency("publish->WM_INPUT");
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "list";
    /* the echo through Wine's own XInput (xinputuap.dll), for comparison */
    if (!strcmp(mode, "wineecho") || !strcmp(mode, "winepageecho")) { _putenv("PROBE_XINPUT=xinputuap.dll"); mode += 4; }
    const unsigned a = argc > 2 ? strtoul(argv[2], NULL, 0) : 0, b = argc > 3 ? strtoul(argv[3], NULL, 0) : 0;
    const double seconds = argc > 2 ? atof(argv[argc > 4 ? 4 : argc - 1]) : 5;

    /* Measure the delivery, not how long this thread waits for a core. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    load_xinput();
    if (strcmp(mode, "hid") && strcmp(mode, "dinput") && strcmp(mode, "raw") && strcmp(mode, "watch") &&
        strcmp(mode, "hidecho") && strcmp(mode, "rawecho") && strcmp(mode, "dinputecho") &&
        strcmp(mode, "hidpage") && strcmp(mode, "dinputpage") && strcmp(mode, "hidx") && strcmp(mode, "hidsem") && strcmp(mode, "dinputrejoin")) ready();
    if (!strcmp(mode, "list")) list();
    else if (!strcmp(mode, "xinput")) xinput(a, argc > 3 ? atof(argv[3]) : 5, argc > 4 ? atoi(argv[4]) : 0);
    else if (!strcmp(mode, "cost")) cost(a);
    else if (!strcmp(mode, "echo")) echo(a, seconds);
    else if (!strcmp(mode, "pageecho")) page_echo(a, seconds);
    else if (!strcmp(mode, "keystroke")) {
        const DWORD end = GetTickCount() + b * 1000;
        XINPUT_KEYSTROKE key;
        while (GetTickCount() < end)
            if (!get_keystroke(a, 0, &key)) printf("key %04x flags %x user %u\n", key.VirtualKey, key.Flags, key.UserIndex);
            else Sleep(1);
    } else if (!strcmp(mode, "rumble")) {
        XINPUT_VIBRATION vibration = {b, argc > 4 ? strtoul(argv[4], NULL, 0) : 0};
        printf("XInputSetState %lu\n", set_state(a, &vibration));
    } else if (!strcmp(mode, "enable")) {
        XINPUT_VIBRATION vibration = {0x1111, 0x2222};
        XINPUT_STATE state;
        set_state(a, &vibration);
        Sleep(100); enable(FALSE); get_state(a, &state);
        printf("disabled: packet %lu buttons %04x\n", state.dwPacketNumber, state.Gamepad.wButtons);
        Sleep(100); enable(TRUE); get_state(a, &state);
        printf("enabled: packet %lu buttons %04x\n", state.dwPacketNumber, state.Gamepad.wButtons);
        Sleep(100);
        vibration.wLeftMotorSpeed = vibration.wRightMotorSpeed = 0;
        set_state(a, &vibration);
    } else if (!strcmp(mode, "hid")) hid(a, b, seconds, FALSE);
    else if (!strcmp(mode, "hidecho")) hid(a, b, seconds, TRUE);
    else if (!strcmp(mode, "hidx")) { match_path = L"&xi_"; hid(a, b, seconds, FALSE); }
    else if (!strcmp(mode, "hidsem")) hid_semantics(a, b);
    else if (!strcmp(mode, "rejoin")) rejoin(a, b, seconds);
    else if (!strcmp(mode, "dinputrejoin")) dinput_rejoin(a, b, seconds);
    else if (!strcmp(mode, "rawecho")) { echo_device = find(a, b); messages(seconds, TRUE); }
    else if (!strcmp(mode, "dinputecho")) { echo_device = find(a, b); dinput(seconds, TRUE); }
    else if (!strcmp(mode, "hidpage")) { map_echo_page(); hid(a, b, seconds, TRUE); }
    else if (!strcmp(mode, "dinputpage")) { map_echo_page(); echo_device = find(a, b); dinput(seconds, TRUE); }
    else if (!strcmp(mode, "feature")) feature(a, b);
    else if (!strcmp(mode, "output")) output(a, b);
    else if (!strcmp(mode, "churn")) churn(seconds);
    else if (!strcmp(mode, "dinput")) dinput(seconds, FALSE);
    else if (!strcmp(mode, "raw")) messages(seconds, TRUE);
    else if (!strcmp(mode, "watch")) messages(seconds, FALSE);
    fflush(stdout);
    return 0;
}
