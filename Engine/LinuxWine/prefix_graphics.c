/* SPDX-License-Identifier: GPL-3.0-only */
/* Bootstrap a private Linux Wine prefix through Wine's registry APIs.
 * This runs in place of "reg add ... Drivers" before a store launch.
 * It does not open a game, create a graphics device or start a process. */
#include <windows.h>
#include <string.h>

static LONG configure_graphics(int vulkan)
{
    static const char *const libraries[] = {
        "dxgi", "d3d11", "d3d10core", "d3d9", "d3d8", "d3d12", "d3d12core"
    };
    static const char order[] = "native,builtin";
    static const char driver[] = "obelisk";
    HKEY key;
    LONG status = RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Wine\\DllOverrides",
                                  0, NULL, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &key, NULL);
    if (status != ERROR_SUCCESS) return status;

    /* A new loader may not have inherited WINEDLLOVERRIDES. Prefer the
     * staged native DLLs, keeping Wine's builtins as a fallback.
     * Existing per-prefix choices (including disabled DLLs) are private. */
    const unsigned count = vulkan ? ARRAYSIZE(libraries) : 2;
    for (unsigned i = 0; i < count; ++i) {
        status = RegQueryValueExA(key, libraries[i], NULL, NULL, NULL, NULL);
        if (status == ERROR_FILE_NOT_FOUND)
            status = RegSetValueExA(key, libraries[i], 0, REG_SZ, (const BYTE *)order, sizeof(order));
        if (status != ERROR_SUCCESS) break;
    }
    RegCloseKey(key);
    if (status != ERROR_SUCCESS) return status;

    status = RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Wine\\Drivers",
                             0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL);
    if (status != ERROR_SUCCESS) return status;
    status = RegSetValueExA(key, "Graphics", 0, REG_SZ, (const BYTE *)driver, sizeof(driver));
    RegCloseKey(key);
    return status;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "apple") && strcmp(argv[1], "vulkan"))) return 2;
    return configure_graphics(!strcmp(argv[1], "vulkan")) == ERROR_SUCCESS ? 0 : 1;
}
