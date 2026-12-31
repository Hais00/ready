// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <openssl/ssl.h>

#include <string>

namespace readysteam::platform::darwin {

class DarwinTlsTrust final {
public:
    // Attaches a Security.framework (SecTrustEvaluateWithError) certificate
    // verification callback to an OpenSSL SSL_CTX.
    // If expected_hostname is empty, the callback reads SNI or X509_VERIFY_PARAM host.
    static bool attach_to_ssl_ctx(SSL_CTX* ctx, std::string expected_hostname = {});

    // Exports trusted macOS root anchor certificates in PEM format for libraries
    // such as IXWebSocket that accept an in-memory CA bundle string.
    static const std::string& system_root_pems();
};

} // namespace readysteam::platform::darwin
