/* SPDX-License-Identifier: GPL-3.0-only */
/* Exercise Wine's real outbound Schannel and the WinHTTP certificate policy.
 * No token, credentials, store data or custom trust overrides are involved. */
#define SECURITY_WIN32
#define UNICODE
#include <windows.h>
#include <security.h>
#include <schannel.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>

static int request(const WCHAR *name, INTERNET_PORT port, int trusted)
{
    HINTERNET session = WinHttpOpen(L"Ready/TLS-test", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return 20;
    WinHttpSetTimeouts(session, 10000, 10000, 10000, 10000);
    DWORD protocol = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocol, sizeof protocol)) return 23;
    HINTERNET server = WinHttpConnect(session, name, port, 0);
    HINTERNET query = server ? WinHttpOpenRequest(server, L"HEAD", L"/", NULL, WINHTTP_NO_REFERER,
                                                WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : NULL;
    DWORD status = 0, bytes = sizeof status;
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    BOOL ok = query && WinHttpSetOption(query, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof redirects) &&
        WinHttpSendRequest(query, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(query, NULL) &&
        WinHttpQueryHeaders(query, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &bytes, NULL);
    DWORD error = ok ? 0 : GetLastError();
    if (query) WinHttpCloseHandle(query);
    if (server) WinHttpCloseHandle(server);
    WinHttpCloseHandle(session);
    printf("READY_TLS endpoint=%s http=%lu error=%lu\n", trusted ? "epic" : "untrusted", status, error);
    if (trusted) return ok && status >= 100 && status <= 599 ? 0 : 21;
    /* The pinned netconn_secure_connect reports INVALID_CA internally
     * then maps it to CHANNEL_ERROR. The harness requires that exact CA
     * diagnostic as well, so arbitrary handshake failures cannot pass. */
    return !ok && (error == ERROR_WINHTTP_SECURE_CHANNEL_ERROR ||
                   error == ERROR_WINHTTP_SECURE_INVALID_CA) ? 0 : 22;
}

int main(int argc, char **argv)
{
    if (argc != 2 && argc != 3) return 2;
    CredHandle handle;
    TimeStamp expiration;
    SECURITY_STATUS rc = AcquireCredentialsHandleW(NULL, UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, NULL,
                                                  NULL, NULL, &handle, &expiration);
    printf("READY_TLS schannel=0x%08lx\n", (unsigned long)rc);
    if (rc != SEC_E_OK) return 18;
    FreeCredentialsHandle(&handle);
    int status = request(L"127.0.0.1", (INTERNET_PORT)atoi(argv[1]), 0);
    if (argc == 3) {
        int remote = request(L"api.epicgames.dev", INTERNET_DEFAULT_HTTPS_PORT, 1);
        if (!status) status = remote;
    }
    return status;
}
