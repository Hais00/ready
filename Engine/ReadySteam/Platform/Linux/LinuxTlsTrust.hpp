// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <openssl/ssl.h>

#include <string>

namespace readysteam::platform::linux_os {

class LinuxTlsTrust final {
public:
    // Attaches OpenSSL X509_STORE verification backed by the system CA bundle
    // (/etc/ssl/certs/ca-certificates.crt, /etc/pki/tls/certs/ca-bundle.crt, etc.)
    // plus strict hostname/IP verification.
    static bool attach_to_ssl_ctx(SSL_CTX* ctx, std::string expected_hostname = {});

    // Returns the first readable system CA bundle path, or empty if none found.
    static std::string find_ca_bundle_path();

    // Loads and caches the system CA bundle PEM text for libraries such as IXWebSocket.
    static const std::string& system_root_pems();
};

} // namespace readysteam::platform::linux_os
