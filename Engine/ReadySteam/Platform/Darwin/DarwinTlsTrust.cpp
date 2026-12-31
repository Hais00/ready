// SPDX-License-Identifier: GPL-3.0-only
#include "Darwin/DarwinTlsTrust.hpp"

#include "Core/Crypto.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace readysteam::platform::darwin {

namespace {

template <typename T>
struct CFDeleter {
    void operator()(T ref) const noexcept {
        if (ref != nullptr) {
            CFRelease(ref);
        }
    }
};

template <typename T>
using CFUnique = std::unique_ptr<std::remove_pointer_t<T>, CFDeleter<T>>;

struct VerifyContext {
    std::string expected_hostname;
};

void destroy_verify_context(void* /*parent*/, void* ptr, CRYPTO_EX_DATA* /*ad*/, int /*idx*/, long /*argl*/, void* /*argp*/) {
    delete static_cast<VerifyContext*>(ptr);
}

int verify_ctx_ex_index() noexcept {
    static const int idx = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, destroy_verify_context);
    return idx;
}

bool x509_to_sec_cert(X509* cert, CFUnique<SecCertificateRef>& out_cert) {
    if (!cert) {
        return false;
    }
    const int der_len = i2d_X509(cert, nullptr);
    if (der_len <= 0) {
        return false;
    }
    std::vector<uint8_t> der(static_cast<size_t>(der_len));
    unsigned char* p = der.data();
    if (i2d_X509(cert, &p) != der_len) {
        return false;
    }
    CFUnique<CFDataRef> cf_data(CFDataCreate(
        kCFAllocatorDefault,
        der.data(),
        static_cast<CFIndex>(der.size())));
    if (!cf_data) {
        return false;
    }
    CFUnique<SecCertificateRef> sec_cert(SecCertificateCreateWithData(kCFAllocatorDefault, cf_data.get()));
    if (!sec_cert) {
        return false;
    }
    out_cert = std::move(sec_cert);
    return true;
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

int darwin_cert_verify_callback(X509_STORE_CTX* store_ctx, void* /*arg*/) {
    if (!store_ctx) {
        return 0;
    }

    X509* leaf = X509_STORE_CTX_get0_cert(store_ctx);
    if (!leaf) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_INVALID_CALL);
        return 0;
    }

    CFUnique<CFMutableArrayRef> cert_array(CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks));
    if (!cert_array) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_OUT_OF_MEM);
        return 0;
    }

    CFUnique<SecCertificateRef> leaf_sec;
    if (!x509_to_sec_cert(leaf, leaf_sec)) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_UNSPECIFIED);
        return 0;
    }
    CFArrayAppendValue(cert_array.get(), leaf_sec.get());

    if (STACK_OF(X509)* untrusted = X509_STORE_CTX_get0_untrusted(store_ctx)) {
        const int count = sk_X509_num(untrusted);
        for (int i = 0; i < count; ++i) {
            X509* extra = sk_X509_value(untrusted, i);
            if (!extra || X509_cmp(extra, leaf) == 0) {
                continue;
            }
            CFUnique<SecCertificateRef> extra_sec;
            if (x509_to_sec_cert(extra, extra_sec)) {
                CFArrayAppendValue(cert_array.get(), extra_sec.get());
            }
        }
    }

    SSL* ssl = static_cast<SSL*>(
        X509_STORE_CTX_get_ex_data(store_ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
    const std::string hostname = resolve_hostname(store_ctx, ssl);
    if (hostname.empty()) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_HOSTNAME_MISMATCH);
        return 0;
    }

    CFUnique<CFStringRef> cf_host(CFStringCreateWithCString(
        kCFAllocatorDefault,
        hostname.c_str(),
        kCFStringEncodingUTF8));
    if (!cf_host) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_OUT_OF_MEM);
        return 0;
    }

    CFUnique<SecPolicyRef> policy(SecPolicyCreateSSL(true, cf_host.get()));
    if (!policy) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }

    SecTrustRef raw_trust = nullptr;
    const OSStatus create_status = SecTrustCreateWithCertificates(cert_array.get(), policy.get(), &raw_trust);
    CFUnique<SecTrustRef> trust(raw_trust);
    if (create_status != errSecSuccess || !trust) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }

    CFErrorRef raw_err = nullptr;
    const bool trusted = SecTrustEvaluateWithError(trust.get(), &raw_err);
    CFUnique<CFErrorRef> trust_err(raw_err);
    if (!trusted) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_CERT_UNTRUSTED);
        return 0;
    }
    return 1;
}

void append_sec_cert_pem(SecCertificateRef cert, std::unordered_set<std::string>& seen_der, std::string& out_pem) {
    if (!cert) {
        return;
    }
    CFUnique<CFDataRef> der_data(SecCertificateCopyData(cert));
    if (!der_data) {
        return;
    }
    const CFIndex len = CFDataGetLength(der_data.get());
    const uint8_t* ptr = CFDataGetBytePtr(der_data.get());
    if (len <= 0 || !ptr) {
        return;
    }
    std::string key(reinterpret_cast<const char*>(ptr), static_cast<size_t>(len));
    if (!seen_der.insert(std::move(key)).second) {
        return;
    }

    const std::string b64 = readysteam::core::base64_encode(
        std::span<const uint8_t>(ptr, static_cast<size_t>(len)));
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

bool has_deny_trust_setting(SecCertificateRef cert, SecTrustSettingsDomain domain) {
    CFArrayRef raw_settings = nullptr;
    if (SecTrustSettingsCopyTrustSettings(cert, domain, &raw_settings) != errSecSuccess || !raw_settings) {
        return false;
    }
    CFUnique<CFArrayRef> settings(raw_settings);
    const CFIndex count = CFArrayGetCount(settings.get());
    for (CFIndex i = 0; i < count; ++i) {
        const auto* dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(settings.get(), i));
        if (!dict || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
            continue;
        }
        const auto* num = static_cast<CFNumberRef>(CFDictionaryGetValue(dict, kSecTrustSettingsResult));
        if (num && CFGetTypeID(num) == CFNumberGetTypeID()) {
            int val = 0;
            if (CFNumberGetValue(num, kCFNumberIntType, &val) && val == kSecTrustSettingsResultDeny) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

bool DarwinTlsTrust::attach_to_ssl_ctx(SSL_CTX* ctx, std::string expected_hostname) {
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
    SSL_CTX_set_cert_verify_callback(ctx, &darwin_cert_verify_callback, nullptr);
    return true;
}

const std::string& DarwinTlsTrust::system_root_pems() {
    static std::once_flag once;
    static std::string cached_pems;

    std::call_once(once, []() {
        std::unordered_set<std::string> seen_der;
        std::string pem_bundle;

        CFArrayRef raw_anchors = nullptr;
        if (SecTrustCopyAnchorCertificates(&raw_anchors) == errSecSuccess && raw_anchors) {
            CFUnique<CFArrayRef> anchors(raw_anchors);
            const CFIndex count = CFArrayGetCount(anchors.get());
            for (CFIndex i = 0; i < count; ++i) {
                auto* cert = reinterpret_cast<SecCertificateRef>(
                    const_cast<void*>(CFArrayGetValueAtIndex(anchors.get(), i)));
                append_sec_cert_pem(cert, seen_der, pem_bundle);
            }
        }

        for (SecTrustSettingsDomain domain : {kSecTrustSettingsDomainAdmin, kSecTrustSettingsDomainUser}) {
            CFArrayRef raw_domain_certs = nullptr;
            if (SecTrustSettingsCopyCertificates(domain, &raw_domain_certs) == errSecSuccess && raw_domain_certs) {
                CFUnique<CFArrayRef> domain_certs(raw_domain_certs);
                const CFIndex count = CFArrayGetCount(domain_certs.get());
                for (CFIndex i = 0; i < count; ++i) {
                    auto* cert = reinterpret_cast<SecCertificateRef>(
                        const_cast<void*>(CFArrayGetValueAtIndex(domain_certs.get(), i)));
                    if (cert && !has_deny_trust_setting(cert, domain)) {
                        append_sec_cert_pem(cert, seen_der, pem_bundle);
                    }
                }
            }
        }

        cached_pems = std::move(pem_bundle);
    });

    return cached_pems;
}

} // namespace readysteam::platform::darwin
