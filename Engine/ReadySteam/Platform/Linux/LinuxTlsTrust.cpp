// SPDX-License-Identifier: GPL-3.0-only
#include "Linux/LinuxTlsTrust.hpp"

#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <array>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

#if defined(__linux__)
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace readysteam::platform::linux_os {

#if defined(__linux__)
namespace {

constexpr std::array<const char*, 5> kCandidateCaBundles = {
    "/etc/ssl/certs/ca-certificates.crt",       // Debian, Ubuntu, Lima, Alpine
    "/etc/pki/tls/certs/ca-bundle.crt",         // RHEL, Fedora, CentOS, Rocky
    "/etc/ssl/ca-bundle.pem",                   // openSUSE
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    "/etc/ssl/cert.pem",
};

constexpr const char* kCandidateCaDir = "/etc/ssl/certs";

bool path_is_readable_file(const char* path) noexcept {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st{};
    if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    return ::access(path, R_OK) == 0;
}

bool path_is_dir(const char* path) noexcept {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st{};
    return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

struct VerifyContext {
    std::string expected_hostname;
};

void destroy_verify_context(
    void* /*parent*/,
    void* ptr,
    CRYPTO_EX_DATA* /*ad*/,
    int /*idx*/,
    long /*argl*/,
    void* /*argp*/) {
    delete static_cast<VerifyContext*>(ptr);
}

int verify_ctx_ex_index() noexcept {
    static const int idx = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, destroy_verify_context);
    return idx;
}

std::string resolve_hostname(X509_STORE_CTX* store_ctx, SSL* ssl) {
    if (ssl) {
        if (SSL_CTX* ssl_ctx = SSL_get_SSL_CTX(ssl)) {
            const int idx = verify_ctx_ex_index();
            if (idx >= 0) {
                if (const auto* vc = static_cast<const VerifyContext*>(SSL_CTX_get_ex_data(ssl_ctx, idx))) {
                    if (!vc->expected_hostname.empty()) {
                        return vc->expected_hostname;
                    }
                }
            }
        }
        if (const char* sni = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name)) {
            if (sni[0] != '\0') {
                return std::string(sni);
            }
        }
    }
    if (X509_VERIFY_PARAM* param = X509_STORE_CTX_get0_param(store_ctx)) {
        if (const char* peer_host = X509_VERIFY_PARAM_get0_host(param, 0)) {
            if (peer_host[0] != '\0') {
                return std::string(peer_host);
            }
        }
    }
    return {};
}

int linux_cert_verify_callback(X509_STORE_CTX* store_ctx, void* /*arg*/) {
    if (!store_ctx) {
        return 0;
    }

    if (X509_verify_cert(store_ctx) != 1) {
        return 0;
    }

    X509* leaf = X509_STORE_CTX_get0_cert(store_ctx);
    if (!leaf) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_INVALID_CALL);
        return 0;
    }

    SSL* ssl = static_cast<SSL*>(
        X509_STORE_CTX_get_ex_data(store_ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
    const std::string hostname = resolve_hostname(store_ctx, ssl);
    if (hostname.empty()) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_HOSTNAME_MISMATCH);
        return 0;
    }

    const int ip_rc = X509_check_ip_asc(leaf, hostname.c_str(), 0);
    if (ip_rc == 1) {
        return 1;
    }
    const int host_rc = X509_check_host(leaf, hostname.data(), hostname.size(), 0, nullptr);
    if (host_rc == 1) {
        return 1;
    }

    X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_HOSTNAME_MISMATCH);
    return 0;
}

} // namespace
#endif // __linux__

std::string LinuxTlsTrust::find_ca_bundle_path() {
#if defined(__linux__)
    for (const char* candidate : kCandidateCaBundles) {
        if (path_is_readable_file(candidate)) {
            return std::string(candidate);
        }
    }
#endif
    return {};
}

bool LinuxTlsTrust::attach_to_ssl_ctx(SSL_CTX* ctx, std::string expected_hostname) {
#if defined(__linux__)
    if (!ctx) {
        return false;
    }

    const int idx = verify_ctx_ex_index();
    if (idx < 0) {
        return false;
    }

    if (!expected_hostname.empty()) {
        auto* prev = static_cast<VerifyContext*>(SSL_CTX_get_ex_data(ctx, idx));
        delete prev;
        auto* vc = new VerifyContext{std::move(expected_hostname)};
        if (SSL_CTX_set_ex_data(ctx, idx, vc) != 1) {
            delete vc;
            return false;
        }
    }

    const std::string bundle = find_ca_bundle_path();
    const char* ca_file = bundle.empty() ? nullptr : bundle.c_str();
    const char* ca_dir = path_is_dir(kCandidateCaDir) ? kCandidateCaDir : nullptr;

    bool store_loaded = false;
    if (ca_file || ca_dir) {
        store_loaded = (SSL_CTX_load_verify_locations(ctx, ca_file, ca_dir) == 1);
    }
    if (!store_loaded) {
        store_loaded = (SSL_CTX_set_default_verify_paths(ctx) == 1);
    }
    if (!store_loaded) {
        return false;
    }

    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_verify_depth(ctx, 10);
    SSL_CTX_set_cert_verify_callback(ctx, &linux_cert_verify_callback, nullptr);
    return true;
#else
    (void)ctx;
    (void)expected_hostname;
    return false;
#endif
}

const std::string& LinuxTlsTrust::system_root_pems() {
    static std::once_flag once;
    static std::string cached_pems;

    std::call_once(once, []() {
#if defined(__linux__)
        const std::string bundle = find_ca_bundle_path();
        if (bundle.empty()) {
            return;
        }
        std::ifstream in(bundle, std::ios::in | std::ios::binary);
        if (!in.is_open()) {
            return;
        }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        if (size <= 0 || size > 16 * 1024 * 1024) {
            return;
        }
        in.seekg(0, std::ios::beg);
        std::string contents(static_cast<size_t>(size), '\0');
        if (in.read(contents.data(), size)) {
            cached_pems = std::move(contents);
        }
#endif
    });

    return cached_pems;
}

} // namespace readysteam::platform::linux_os
