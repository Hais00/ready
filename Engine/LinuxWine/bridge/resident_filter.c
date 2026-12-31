/* SPDX-License-Identifier: GPL-3.0-only */
/* Limit Wine's alternate loader to one requested executable stem for
 * this private wineserver lifetime. Never overwrite an existing rule. */
#include <windows.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc != 2 || !*argv[1] || strpbrk(argv[1], "\\/:")) return 1;
    HKEY key;
    DWORD disposition;
    LONG result = RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\CrossOver\\UseAltLoader", 0, NULL,
        REG_OPTION_VOLATILE, KEY_SET_VALUE, NULL, &key, &disposition);
    if (result != ERROR_SUCCESS) return 2;
    if (disposition != REG_CREATED_NEW_KEY) {
        RegCloseKey(key);
        return 3;
    }
    result = RegSetValueExA(key, argv[1], 0, REG_SZ, (const BYTE *)"1", 2);
    RegCloseKey(key);
    return result == ERROR_SUCCESS ? 0 : 4;
}
