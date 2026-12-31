// SPDX-License-Identifier: GPL-3.0-only
#include "Windows/WindowsProcess.hpp"

#include "Core/StringUtils.hpp"

#include <cstring>
#include <vector>

namespace readysteam::platform::windows {

namespace {

void write_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void write_u64_le(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
    }
}

uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64_le(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

} // namespace

WindowsJobObject::~WindowsJobObject() {
    close();
}

WindowsJobObject::WindowsJobObject(WindowsJobObject&& other) noexcept : job_(other.job_) {
    other.job_ = kInvalidHandle;
}

WindowsJobObject& WindowsJobObject::operator=(WindowsJobObject&& other) noexcept {
    if (this != &other) {
        close();
        job_ = other.job_;
        other.job_ = kInvalidHandle;
    }
    return *this;
}

bool WindowsJobObject::create_kill_on_close() noexcept {
#ifdef _WIN32
    close();
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        return false;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(
            job,
            JobObjectExtendedLimitInformation,
            &info,
            sizeof(info))) {
        CloseHandle(job);
        return false;
    }

    job_ = job;
    return true;
#else
    return false;
#endif
}

bool WindowsJobObject::assign_process(Handle process_handle) const noexcept {
#ifdef _WIN32
    if (!job_ || !process_handle || process_handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    return AssignProcessToJobObject(job_, process_handle) != FALSE;
#else
    (void)process_handle;
    return false;
#endif
}

void WindowsJobObject::close() noexcept {
#ifdef _WIN32
    if (job_ != nullptr) {
        CloseHandle(job_);
        job_ = nullptr;
    }
#else
    job_ = nullptr;
#endif
}

bool RdyAuth1Payload::is_valid() const noexcept {
    return app_id != 0 &&
           core::is_valid_individual_steam_id(steam_id) &&
           !pipe_name.empty() &&
           pipe_name.size() <= 256 &&
           session_secret.size() == 32;
}

void RdyAuth1Payload::clear() noexcept {
    app_id = 0;
    steam_id = 0;
    pipe_name.clear();
    session_secret.clear();
}

bool RdyAuth1Payload::encode(core::SecretBuffer& out_encoded) const {
    if (!is_valid()) {
        return false;
    }

    std::vector<uint8_t> raw;
    raw.reserve(4 + 8 + 2 + pipe_name.size() + 2 + session_secret.size());
    write_u32_le(raw, app_id);
    write_u64_le(raw, steam_id);
    raw.push_back(static_cast<uint8_t>(pipe_name.size() & 0xFFu));
    raw.push_back(static_cast<uint8_t>((pipe_name.size() >> 8) & 0xFFu));
    raw.insert(raw.end(), pipe_name.begin(), pipe_name.end());
    raw.push_back(static_cast<uint8_t>(session_secret.size() & 0xFFu));
    raw.push_back(static_cast<uint8_t>((session_secret.size() >> 8) & 0xFFu));
    raw.insert(raw.end(), session_secret.data(), session_secret.data() + session_secret.size());

    const std::string b64 = core::base64_encode(raw);
    if (!raw.empty()) {
        std::memset(raw.data(), 0, raw.size());
    }
    if (b64.empty()) {
        return false;
    }

    std::string combined;
    combined.reserve(kMagicPrefix.size() + b64.size());
    combined.append(kMagicPrefix);
    combined.append(b64);
    out_encoded.assign(combined);
    std::memset(combined.data(), 0, combined.size());
    return true;
}

bool RdyAuth1Payload::decode(std::string_view encoded, RdyAuth1Payload& out_payload) {
    out_payload.clear();
    if (encoded.size() <= kMagicPrefix.size() ||
        encoded.substr(0, kMagicPrefix.size()) != kMagicPrefix) {
        return false;
    }

    std::vector<uint8_t> raw;
    if (!core::base64_decode(encoded.substr(kMagicPrefix.size()), raw)) {
        return false;
    }
    auto cleanup = [&]() {
        if (!raw.empty()) {
            std::memset(raw.data(), 0, raw.size());
        }
    };

    if (raw.size() < 4 + 8 + 2 + 2) {
        cleanup();
        return false;
    }

    size_t pos = 0;
    const uint32_t app = read_u32_le(raw.data() + pos);
    pos += 4;
    const uint64_t sid = read_u64_le(raw.data() + pos);
    pos += 8;

    const size_t pipe_len = static_cast<size_t>(raw[pos]) | (static_cast<size_t>(raw[pos + 1]) << 8);
    pos += 2;
    if (pipe_len == 0 || pipe_len > 256 || pos + pipe_len + 2 > raw.size()) {
        cleanup();
        return false;
    }
    std::string pipe(reinterpret_cast<const char*>(raw.data() + pos), pipe_len);
    pos += pipe_len;

    const size_t sec_len = static_cast<size_t>(raw[pos]) | (static_cast<size_t>(raw[pos + 1]) << 8);
    pos += 2;
    if (sec_len != 32 || pos + sec_len != raw.size()) {
        cleanup();
        return false;
    }

    RdyAuth1Payload parsed;
    parsed.app_id = app;
    parsed.steam_id = sid;
    parsed.pipe_name = std::move(pipe);
    parsed.session_secret.assign(std::span<const uint8_t>(raw.data() + pos, sec_len));
    cleanup();

    if (!parsed.is_valid()) {
        parsed.clear();
        return false;
    }
    out_payload = std::move(parsed);
    return true;
}

bool WindowsProcess::prepare_inherited_handle_list(
    std::span<const Handle> handles,
    std::vector<Handle>& out_validated_handles) noexcept {
    out_validated_handles.clear();
#ifdef _WIN32
    for (Handle h : handles) {
        if (h == nullptr || h == INVALID_HANDLE_VALUE) {
            return false;
        }
        if (!SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
            return false;
        }
        out_validated_handles.push_back(h);
    }
    return true;
#else
    (void)handles;
    return false;
#endif
}

} // namespace readysteam::platform::windows
