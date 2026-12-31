// SPDX-License-Identifier: GPL-3.0-only
#include "Windows/WindowsTlsTrust.hpp"

#include "Core/Crypto.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <wincrypt.h>
#endif

#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace readysteam::platform::windows {

#ifdef _WIN32
namespace {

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

struct CertStoreDeleter {
    void operator()(HCERTSTORE store) const noexcept {
        if (store != nullptr) {
            CertCloseStore(store, 0);
        }
    }
};

struct CertContextDeleter {
    void operator()(PCCERT_CONTEXT ctx) const noexcept {
        if (ctx != nullptr) {
            CertFreeCertificateContext(ctx);
        }
    }
};

struct CertChainDeleter {
    void operator()(PCCERT_CHAIN_CONTEXT chain) const noexcept {
        if (chain != nullptr) {
            CertFreeCertificateChain(chain);
        }
    }
};

using CertStorePtr = std::unique_ptr<void, CertStoreDeleter>;
using CertContextPtr = std::unique_ptr<const CERT_CONTEXT, CertContextDeleter>;
using CertChainPtr = std::unique_ptr<const CERT_CHAIN_CONTEXT, CertChainDeleter>;

bool x509_to_der(X509* cert, std::vector<uint8_t>& out_der) {
    if (!cert) {
        return false;
    }
    const int der_len = i2d_X509(cert, nullptr);
    if (der_len <= 0) {
        return false;
    }
    out_der.resize(static_cast<size_t>(der_len));
    unsigned char* p = out_der.data();
    return i2d_X509(cert, &p) == der_len;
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

std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            utf8.data(),
            static_cast<int>(utf8.size()),
            wide.data(),
            needed) != needed) {
        return {};
    }
    return wide;
}

int windows_cert_verify_callback(X509_STORE_CTX* store_ctx, void* /*arg*/) {
    if (!store_ctx) {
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
    const std::wstring wide_host = utf8_to_wide(hostname);
    if (wide_host.empty()) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_HOSTNAME_MISMATCH);
        return 0;
    }

    CertStorePtr mem_store(CertOpenStore(
        CERT_STORE_PROV_MEMORY,
        0,
        0,
        CERT_STORE_DEFER_CLOSE_UNTIL_LAST_FREE_FLAG,
        nullptr));
    if (!mem_store) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_OUT_OF_MEM);
        return 0;
    }

    std::vector<uint8_t> leaf_der;
    if (!x509_to_der(leaf, leaf_der)) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_UNSPECIFIED);
        return 0;
    }

    PCCERT_CONTEXT raw_leaf_ctx = nullptr;
    if (!CertAddEncodedCertificateToStore(
            mem_store.get(),
            X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
            leaf_der.data(),
            static_cast<DWORD>(leaf_der.size()),
            CERT_STORE_ADD_ALWAYS,
            &raw_leaf_ctx) ||
        !raw_leaf_ctx) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_UNSPECIFIED);
        return 0;
    }
    CertContextPtr leaf_ctx(raw_leaf_ctx);

    if (STACK_OF(X509)* untrusted = X509_STORE_CTX_get0_untrusted(store_ctx)) {
        const int count = sk_X509_num(untrusted);
        for (int i = 0; i < count; ++i) {
            X509* extra = sk_X509_value(untrusted, i);
            if (!extra || X509_cmp(extra, leaf) == 0) {
                continue;
            }
            std::vector<uint8_t> extra_der;
            if (x509_to_der(extra, extra_der)) {
                CertAddEncodedCertificateToStore(
                    mem_store.get(),
                    X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                    extra_der.data(),
                    static_cast<DWORD>(extra_der.size()),
                    CERT_STORE_ADD_USE_EXISTING,
                    nullptr);
            }
        }
    }

    // Ensure system ROOT store is accessible.
    CertStorePtr root_store(CertOpenSystemStoreW(0, L"ROOT"));
    if (!root_store) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }

    CERT_CHAIN_PARA chain_para{};
    chain_para.cbSize = sizeof(chain_para);

    PCCERT_CHAIN_CONTEXT raw_chain = nullptr;
    const DWORD chain_flags = CERT_CHAIN_CACHE_END_CERT | CERT_CHAIN_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT;
    if (!CertGetCertificateChain(
            nullptr,
            leaf_ctx.get(),
            nullptr,
            mem_store.get(),
            &chain_para,
            chain_flags,
            nullptr,
            &raw_chain) ||
        !raw_chain) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_CERT_UNTRUSTED);
        return 0;
    }
    CertChainPtr chain_ctx(raw_chain);

    SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl_para{};
    ssl_para.cbSize = sizeof(ssl_para);
    ssl_para.dwAuthType = AUTHTYPE_SERVER;
    ssl_para.fdwChecks = 0;
    ssl_para.pwszServerName = const_cast<LPWSTR>(wide_host.c_str());

    CERT_CHAIN_POLICY_PARA policy_para{};
    policy_para.cbSize = sizeof(policy_para);
    policy_para.pvExtraPolicyPara = &ssl_para;

    CERT_CHAIN_POLICY_STATUS policy_status{};
    policy_status.cbSize = sizeof(policy_status);

    if (!CertVerifyCertificateChainPolicy(
            CERT_CHAIN_POLICY_SSL,
            chain_ctx.get(),
            &policy_para,
            &policy_status)) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }

    if (policy_status.dwError != ERROR_SUCCESS) {
        if (policy_status.dwError == static_cast<DWORD>(CERT_E_CN_NO_MATCH)) {
            X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_HOSTNAME_MISMATCH);
        } else if (policy_status.dwError == static_cast<DWORD>(CERT_E_EXPIRED)) {
            X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_CERT_HAS_EXPIRED);
        } else if (policy_status.dwError == static_cast<DWORD>(CERT_E_REVOKED)) {
            X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_CERT_REVOKED);
        } else {
            X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_CERT_UNTRUSTED);
        }
        return 0;
    }

    return 1;
}

void append_der_pem(
    const uint8_t* der,
    size_t der_len,
    std::unordered_set<std::string>& seen_der,
    std::string& out_pem) {
    if (!der || der_len == 0) {
        return;
    }
    std::string key(reinterpret_cast<const char*>(der), der_len);
    if (!seen_der.insert(std::move(key)).second) {
        return;
    }
    const std::string b64 = readysteam::core::base64_encode(std::span<const uint8_t>(der, der_len));
    if (b64.empty()) {
        return;
    }
    out_pem.append("-----BEGIN CERTIFICATE-----\n");
    for (size_t i = 0; i < b64.size(); i += 64) {
        const size_t chunk = std::min<size_t>(64, b64.size() - i);
        out_pem.append(b64, i, chunk);
        out_pem.push_back('\n');
    }
    out_pem.append("-----END CERTIFICATE-----\n");
}

} // namespace
#endif // _WIN32

bool WindowsTlsTrust::attach_to_ssl_ctx(SSL_CTX* ctx, std::string expected_hostname) {
#ifdef _WIN32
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

    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_cert_verify_callback(ctx, &windows_cert_verify_callback, nullptr);
    return true;
#else
    (void)ctx;
    (void)expected_hostname;
    return false;
#endif
}

const std::string& WindowsTlsTrust::system_root_pems() {
    static std::once_flag once;
    static std::string cached_pems;

    std::call_once(once, []() {
#ifdef _WIN32
        std::unordered_set<std::string> seen_der;
        std::string pem_bundle;

        CertStorePtr root_store(CertOpenSystemStoreW(0, L"ROOT"));
        if (root_store) {
            PCCERT_CONTEXT cert = nullptr;
            while ((cert = CertEnumCertificatesInStore(root_store.get(), cert)) != nullptr) {
                if (cert->dwCertEncodingType == X509_ASN_ENCODING &&
                    cert->pbCertEncoded &&
                    cert->cbCertEncoded > 0) {
                    append_der_pem(cert->pbCertEncoded, cert->cbCertEncoded, seen_der, pem_bundle);
                }
            }
        }
        cached_pems = std::move(pem_bundle);
#endif
    });

    return cached_pems;
}

} // namespace readysteam::platform::windows
