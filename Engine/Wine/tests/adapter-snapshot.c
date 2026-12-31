// SPDX-License-Identifier: GPL-3.0-only
// Build with llvm-mingw and run in a Ready prefix with a stable set of interfaces.
// x86_64-w64-mingw32-clang adapter-snapshot.c -liphlpapi -lole32 -luuid -o adapter-snapshot.exe
#define COBJMACROS
#define _WIN32_WINNT 0x0a00
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <initguid.h>
#include <netlistmgr.h>
#include <stdio.h>
#include <stdlib.h>

static int check_connections(IP_ADAPTER_ADDRESSES *adapters)
{
    INetworkListManager *manager = NULL;
    IEnumNetworkConnections *items = NULL;
    INetworkConnection *item;
    ULONG fetched;
    int ok = 0;
    HRESULT hr = CoCreateInstance(&CLSID_NetworkListManager, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_INetworkListManager, (void **)&manager);
    if (FAILED(hr)) return 0;
    if (FAILED(INetworkListManager_GetNetworkConnections(manager, &items))) goto done;
    while ((hr = IEnumNetworkConnections_Next(items, 1, &item, &fetched)) == S_OK) {
        GUID id, connection, expected;
        IP_ADAPTER_ADDRESSES *entry;
        int valid = fetched == 1 && SUCCEEDED(INetworkConnection_GetAdapterId(item, &id)) &&
                    SUCCEEDED(INetworkConnection_GetConnectionId(item, &connection)) &&
                    IsEqualGUID(&id, &connection);
        INetworkConnection_Release(item);
        if (!valid) goto done;
        for (entry = adapters; entry; entry = entry->Next) {
            if (!entry->IfIndex || !wcscmp(entry->FriendlyName, L"lo")) continue;
            if (ConvertInterfaceLuidToGuid(&entry->Luid, &expected)) goto done;
            if (IsEqualGUID(&id, &expected)) break;
        }
        if (!entry) goto done;
        entry->IfIndex = 0; // Consume this entry in the private result buffer.
    }
    if (hr != S_FALSE) goto done;
    for (; adapters; adapters = adapters->Next)
        if (adapters->IfIndex && wcscmp(adapters->FriendlyName, L"lo")) goto done;
    ok = 1;
done:
    if (items) IEnumNetworkConnections_Release(items);
    INetworkListManager_Release(manager);
    return ok;
}

static int check_snapshot(ULONG family)
{
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                        GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    IP_ADAPTER_ADDRESSES *adapters = NULL, *entry;
    ULONG size = 0, status;
    int ok = 0;
    if (GetAdaptersAddresses(family, flags, NULL, NULL, &size) != ERROR_BUFFER_OVERFLOW) return 0;
    adapters = malloc(size);
    if (!adapters) return 0;
    status = GetAdaptersAddresses(family, flags, NULL, adapters, &size);
    if (status != ERROR_SUCCESS) goto done;
    for (entry = adapters; entry; entry = entry->Next) {
        WCHAR name[64];
        GUID parsed, expected;
        NET_LUID luid;
        if (!entry->AdapterName || !entry->FriendlyName ||
            !MultiByteToWideChar(CP_ACP, 0, entry->AdapterName, -1, name, 64) ||
            FAILED(CLSIDFromString(name, &parsed)) ||
            ConvertInterfaceIndexToLuid(entry->IfIndex, &luid) || luid.Value != entry->Luid.Value ||
            ConvertInterfaceLuidToGuid(&luid, &expected) || !IsEqualGUID(&parsed, &expected))
            goto done;
    }
    ok = family != AF_UNSPEC || check_connections(adapters);
done:
    free(adapters);
    return ok;
}

int main(void)
{
    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) return 1;
    int ok = check_snapshot(AF_INET) && check_snapshot(AF_INET6) && check_snapshot(AF_UNSPEC);
    CoUninitialize();
    puts(ok ? "Adapter snapshot passed" : "Adapter snapshot failed");
    return ok ? 0 : 1;
}
