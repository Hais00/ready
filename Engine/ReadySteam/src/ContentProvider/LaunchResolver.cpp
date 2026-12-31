// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/LaunchResolver.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"

#include <nlohmann/json.hpp>

#if defined(__APPLE__)
#  include <CoreFoundation/CoreFoundation.h>
#endif

#if !defined(_WIN32)
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <limits>
#include <unordered_map>

namespace readysteam::content_provider {

namespace {

constexpr size_t kMaxArgStringBytes = 131072u;
constexpr size_t kMaxArgCount = 1024u;
constexpr size_t kMaxPathBytes = 32768u;
constexpr uint32_t kMaxPeOffset = 1024u * 1024u;
constexpr uint32_t kMaxMachoCmdBytes = 1024u * 1024u;
constexpr uint32_t kMaxMachoNCmds = 4096u;
constexpr uint32_t kMaxFatSlices = 64u;
constexpr size_t kMaxPlistBytes = 1024u * 1024u;

void set_issue(LaunchIssue* out, std::string_view code, std::string_view msg, std::string_view source = {}) {
    if (out) {
        out->code = std::string(code);
        out->message = std::string(msg);
        if (!source.empty()) {
            out->source = std::string(source);
        }
    }
}

bool is_path_within_root(
    const std::filesystem::path& candidate,
    const std::filesystem::path& canonical_root) {
    auto root_it = canonical_root.begin();
    auto cand_it = candidate.begin();
    for (; root_it != canonical_root.end(); ++root_it, ++cand_it) {
        if (cand_it == candidate.end() || *root_it != *cand_it) {
            return false;
        }
    }
    return true;
}

uint16_t read_u16(const uint8_t* p, bool little_endian) noexcept {
    if (little_endian) {
        return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    }
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

uint32_t read_u32(const uint8_t* p, bool little_endian) noexcept {
    if (little_endian) {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t read_u64(const uint8_t* p, bool little_endian) noexcept {
    uint64_t v = 0;
    if (little_endian) {
        for (int i = 0; i < 8; ++i) {
            v |= static_cast<uint64_t>(p[i]) << (8 * i);
        }
    } else {
        for (int i = 0; i < 8; ++i) {
            v = (v << 8) | static_cast<uint64_t>(p[i]);
        }
    }
    return v;
}

bool read_regular_file_nofollow(
    const std::filesystem::path& path,
    size_t max_bytes,
    std::vector<uint8_t>& out_bytes,
    uint64_t* out_file_size = nullptr) {
#if defined(_WIN32)
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
        return false;
    }
    const uint64_t fsize = std::filesystem::file_size(path, ec);
    if (ec) {
        return false;
    }
    if (out_file_size) {
        *out_file_size = fsize;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return false;
    }
    const size_t to_read = static_cast<size_t>(std::min<uint64_t>(fsize, max_bytes));
    out_bytes.resize(to_read);
    if (to_read > 0 && !ifs.read(reinterpret_cast<char*>(out_bytes.data()), static_cast<std::streamsize>(to_read))) {
        return false;
    }
    return true;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct Guard {
        int fd;
        ~Guard() { ::close(fd); }
    } guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return false;
    }
    const uint64_t fsize = static_cast<uint64_t>(st.st_size);
    if (out_file_size) {
        *out_file_size = fsize;
    }
    const size_t to_read = static_cast<size_t>(std::min<uint64_t>(fsize, max_bytes));
    out_bytes.resize(to_read);
    size_t total = 0;
    while (total < to_read) {
        const ssize_t n = ::read(fd, out_bytes.data() + total, to_read - total);
        if (n <= 0) {
            return false;
        }
        total += static_cast<size_t>(n);
    }
    return true;
#endif
}

bool read_file_range_nofollow(
    const std::filesystem::path& path,
    uint64_t offset,
    size_t length,
    std::vector<uint8_t>& out_bytes) {
#if defined(_WIN32)
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return false;
    }
    ifs.seekg(static_cast<std::streamoff>(offset));
    if (!ifs) {
        return false;
    }
    out_bytes.resize(length);
    if (length > 0 && !ifs.read(reinterpret_cast<char*>(out_bytes.data()), static_cast<std::streamsize>(length))) {
        return false;
    }
    return true;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct Guard {
        int fd;
        ~Guard() { ::close(fd); }
    } guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return false;
    }
    const uint64_t fsize = static_cast<uint64_t>(st.st_size);
    if (offset > fsize || length > fsize - offset) {
        return false;
    }
    out_bytes.resize(length);
    size_t total = 0;
    while (total < length) {
        const ssize_t n = ::pread(
            fd,
            out_bytes.data() + total,
            length - total,
            static_cast<off_t>(offset + total));
        if (n <= 0) {
            return false;
        }
        total += static_cast<size_t>(n);
    }
    return true;
#endif
}

struct ParsedInfoPlist {
    bool requires_iphone_os{false};
    std::string bundle_executable;
};

std::string unescape_xml(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            auto rem = s.substr(i);
            if (rem.rfind("&amp;", 0) == 0) { out.push_back('&'); i += 4; continue; }
            if (rem.rfind("&lt;", 0) == 0) { out.push_back('<'); i += 3; continue; }
            if (rem.rfind("&gt;", 0) == 0) { out.push_back('>'); i += 3; continue; }
            if (rem.rfind("&quot;", 0) == 0) { out.push_back('"'); i += 5; continue; }
            if (rem.rfind("&apos;", 0) == 0) { out.push_back('\''); i += 5; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

bool parse_xml_info_plist(std::string_view xml, ParsedInfoPlist& out) {
    // Simple non-allocating XML plist scanner for top-level <dict> <key>...</key> pairs.
    const size_t dict_pos = xml.find("<dict>");
    if (dict_pos == std::string_view::npos) {
        return false;
    }
    int depth = 0;
    size_t pos = dict_pos;
    std::string current_key;
    bool have_key = false;

    while (pos < xml.size()) {
        const size_t lt = xml.find('<', pos);
        if (lt == std::string_view::npos) {
            break;
        }
        const size_t gt = xml.find('>', lt + 1);
        if (gt == std::string_view::npos) {
            return false;
        }
        const std::string_view tag = core::trim(xml.substr(lt + 1, gt - lt - 1));
        pos = gt + 1;

        if (tag.empty() || tag.front() == '?' || tag.front() == '!') {
            continue;
        }
        if (tag == "dict" || tag == "array") {
            ++depth;
            continue;
        }
        if (tag == "/dict" || tag == "/array") {
            --depth;
            if (depth <= 0) {
                break;
            }
            continue;
        }
        if (depth != 1) {
            continue;
        }

        if (tag == "key") {
            const size_t close = xml.find("</key>", pos);
            if (close == std::string_view::npos) {
                return false;
            }
            current_key = unescape_xml(core::trim(xml.substr(pos, close - pos)));
            have_key = true;
            pos = close + 6;
            continue;
        }

        if (!have_key) {
            continue;
        }

        if (tag == "true/" || tag == "true /") {
            if (current_key == "LSRequiresIPhoneOS") {
                out.requires_iphone_os = true;
            }
            have_key = false;
        } else if (tag == "false/" || tag == "false /") {
            if (current_key == "LSRequiresIPhoneOS") {
                out.requires_iphone_os = false;
            }
            have_key = false;
        } else if (tag == "string") {
            const size_t close = xml.find("</string>", pos);
            if (close == std::string_view::npos) {
                return false;
            }
            const std::string val = unescape_xml(xml.substr(pos, close - pos));
            if (current_key == "CFBundleExecutable") {
                out.bundle_executable = val;
            }
            pos = close + 9;
            have_key = false;
        } else {
            have_key = false;
        }
    }
    return true;
}

bool parse_info_plist_bytes(std::span<const uint8_t> bytes, ParsedInfoPlist& out) {
    if (bytes.empty() || bytes.size() > kMaxPlistBytes) {
        return false;
    }
#if defined(__APPLE__)
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, bytes.data(), static_cast<CFIndex>(bytes.size()));
    if (!data) {
        return false;
    }
    CFPropertyListRef plist = CFPropertyListCreateWithData(
        kCFAllocatorDefault,
        data,
        kCFPropertyListImmutable,
        nullptr,
        nullptr);
    CFRelease(data);
    if (!plist) {
        return false;
    }
    if (CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return false;
    }
    auto dict = static_cast<CFDictionaryRef>(plist);
    const void* ios_val = CFDictionaryGetValue(dict, CFSTR("LSRequiresIPhoneOS"));
    if (ios_val && CFGetTypeID(ios_val) == CFBooleanGetTypeID()) {
        out.requires_iphone_os = CFBooleanGetValue(static_cast<CFBooleanRef>(ios_val));
    }
    const void* exe_val = CFDictionaryGetValue(dict, CFSTR("CFBundleExecutable"));
    if (exe_val && CFGetTypeID(exe_val) == CFStringGetTypeID()) {
        auto cf_str = static_cast<CFStringRef>(exe_val);
        const CFIndex len = CFStringGetLength(cf_str);
        const CFIndex max_utf8 = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
        std::string buf(static_cast<size_t>(max_utf8), '\0');
        if (CFStringGetCString(cf_str, buf.data(), max_utf8, kCFStringEncodingUTF8)) {
            buf.resize(std::strlen(buf.c_str()));
            out.bundle_executable = std::move(buf);
        }
    }
    CFRelease(plist);
    return true;
#else
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return parse_xml_info_plist(text, out);
#endif
}

bool is_executable_file_permission(const std::filesystem::path& path) {
#if defined(_WIN32)
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
#else
    return ::access(path.c_str(), X_OK) == 0;
#endif
}

bool check_macho_slice(
    const std::filesystem::path& exe_path,
    uint64_t offset,
    uint64_t slice_size,
    uint64_t file_size,
    bool has_expected_cpu,
    uint32_t expected_cpu,
    uint32_t& out_cpu,
    LaunchIssue* out_issue) {
    if (slice_size < 28u || offset > file_size || slice_size > file_size - offset) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }

    std::vector<uint8_t> hdr;
    if (!read_file_range_nofollow(exe_path, offset, 32u, hdr) || hdr.size() < 28u) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }

    const uint32_t magic_be = read_u32(hdr.data(), false);
    bool little_endian = false;
    bool is_64 = false;
    // Check raw bytes as in launch_resolver.py:
    // '\xcf\xfa\xed\xfe' (MH_MAGIC_64 LE), '\xce\xfa\xed\xfe' (MH_MAGIC LE)
    // '\xfe\xed\xfa\xcf' (MH_CIGAM_64 BE), '\xfe\xed\xfa\xce' (MH_CIGAM BE)
    if (magic_be == 0xCFFAEDFEu) {
        little_endian = true;
        is_64 = true;
    } else if (magic_be == 0xCEFAEDFEu) {
        little_endian = true;
        is_64 = false;
    } else if (magic_be == 0xFEEDFACFu) {
        little_endian = false;
        is_64 = true;
    } else if (magic_be == 0xFEEDFACEu) {
        little_endian = false;
        is_64 = false;
    } else {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }

    const size_t header_size = is_64 ? 32u : 28u;
    if (hdr.size() < header_size) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }

    const uint32_t cpu = read_u32(hdr.data() + 4, little_endian);
    const uint32_t filetype = read_u32(hdr.data() + 12, little_endian);
    const uint32_t ncmds = read_u32(hdr.data() + 16, little_endian);
    const uint32_t cmdbytes = read_u32(hdr.data() + 20, little_endian);

    if (has_expected_cpu && cpu != expected_cpu) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }
    if (filetype != 2u || ncmds > kMaxMachoNCmds || cmdbytes > kMaxMachoCmdBytes) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }
    if (static_cast<uint64_t>(header_size) + cmdbytes > slice_size) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }

    std::vector<uint8_t> cmds;
    if (cmdbytes > 0 && !read_file_range_nofollow(exe_path, offset + header_size, cmdbytes, cmds)) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }

    size_t at = 0;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (at + 8u > cmds.size()) {
            set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
            return false;
        }
        const uint32_t cmd = read_u32(cmds.data() + at, little_endian);
        const uint32_t cmdsize = read_u32(cmds.data() + at + 4, little_endian);
        if (cmdsize < 8u || cmdsize > cmds.size() - at) {
            set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
            return false;
        }

        if (cmd == 0x32u) { // LC_BUILD_VERSION
            if (cmdsize < 24u) {
                set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
                return false;
            }
            const uint32_t platform = read_u32(cmds.data() + at + 8, little_endian);
            if (platform != 1u && platform != 6u) {
                set_issue(
                    out_issue,
                    "unsupported_platform",
                    "Mach-O targets iOS, a simulator, or another non-macOS platform");
                return false;
            }
        } else if (cmd == 0x25u || cmd == 0x2Fu || cmd == 0x30u) {
            // LC_VERSION_MIN_IPHONEOS (0x25), LC_VERSION_MIN_TVOS (0x2F), LC_VERSION_MIN_WATCHOS (0x30)
            set_issue(out_issue, "unsupported_platform", "Mach-O targets a non-macOS platform");
            return false;
        }

        at += cmdsize;
    }

    out_cpu = cpu;
    return true;
}

bool contains_command_template(const std::vector<std::string>& args) {
    for (const std::string& arg : args) {
        const std::string lower = core::ascii_tolower(arg);
        if (lower.find("%command%") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string compute_candidate_id(
    std::string_view platform_str,
    std::string_view rel_exe,
    const std::vector<std::string>& args,
    std::string_view rel_cwd) {
    nlohmann::json arr = nlohmann::json::array();
    arr.push_back(std::string(rel_exe));
    arr.push_back(args);
    arr.push_back(std::string(rel_cwd));
    const std::string serialized = arr.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    std::array<uint8_t, 32> digest{};
    core::sha256(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(serialized.data()), serialized.size()),
        digest);
    const std::string hex = core::hex_encode(digest, false);
    return std::string(platform_str) + ":" + hex.substr(0, 12);
}

bool arch_matches_osarch(std::string_view osarch_raw, LaunchArchitecture arch) {
    const std::string arch_str = core::ascii_tolower(core::trim(osarch_raw));
    if (arch_str.empty()) {
        return true;
    }
    if (arch_str == "32" || arch_str == "x86") {
        return arch == LaunchArchitecture::X86;
    }
    if (arch_str == "64") {
        return arch == LaunchArchitecture::X86_64 ||
               arch == LaunchArchitecture::Arm64 ||
               arch == LaunchArchitecture::Arm64EC ||
               arch == LaunchArchitecture::Universal;
    }
    if (arch_str == "x86_64") {
        return arch == LaunchArchitecture::X86_64 || arch == LaunchArchitecture::Universal;
    }
    if (arch_str == "arm64") {
        return arch == LaunchArchitecture::Arm64 || arch == LaunchArchitecture::Universal;
    }
    if (arch_str == "arm64ec") {
        return arch == LaunchArchitecture::Arm64EC;
    }
    return true;
}

} // namespace

std::string_view to_string(LaunchPlatform platform) noexcept {
    switch (platform) {
        case LaunchPlatform::Windows: return "windows";
        case LaunchPlatform::MacOS: return "macOS";
    }
    return "windows";
}

std::string_view to_string(LaunchArchitecture arch) noexcept {
    switch (arch) {
        case LaunchArchitecture::Unknown: return "unknown";
        case LaunchArchitecture::X86: return "x86";
        case LaunchArchitecture::X86_64: return "x86_64";
        case LaunchArchitecture::Arm64: return "arm64";
        case LaunchArchitecture::Arm64EC: return "arm64ec";
        case LaunchArchitecture::Universal: return "universal";
    }
    return "unknown";
}

bool LaunchResolver::parse_windows_arguments(
    std::string_view command,
    std::vector<std::string>& out_args,
    LaunchIssue* out_issue) {
    out_args.clear();
    if (command.size() > kMaxArgStringBytes ||
        command.find('\0') != std::string_view::npos) {
        set_issue(out_issue, "invalid_launch_metadata", "Invalid Windows argument string");
        return false;
    }

    size_t at = 0;
    while (at < command.size()) {
        while (at < command.size() && (command[at] == ' ' || command[at] == '\t')) {
            ++at;
        }
        if (at >= command.size()) {
            break;
        }

        std::string arg;
        bool quoted = false;
        while (at < command.size()) {
            const char c = command[at];
            if ((c == ' ' || c == '\t') && !quoted) {
                break;
            }
            size_t slashes = 0;
            while (at < command.size() && command[at] == '\\') {
                ++slashes;
                ++at;
            }
            if (at < command.size() && command[at] == '"') {
                arg.append(slashes / 2u, '\\');
                if ((slashes % 2u) != 0u) {
                    arg.push_back('"');
                    ++at;
                } else if (quoted && at + 1 < command.size() && command[at + 1] == '"') {
                    arg.push_back('"');
                    at += 2;
                } else {
                    quoted = !quoted;
                    ++at;
                }
                continue;
            }
            arg.append(slashes, '\\');
            if (at >= command.size()) {
                break;
            }
            if ((command[at] == ' ' || command[at] == '\t') && !quoted) {
                break;
            }
            arg.push_back(command[at]);
            ++at;
        }

        out_args.push_back(std::move(arg));
        if (out_args.size() > kMaxArgCount) {
            out_args.clear();
            set_issue(out_issue, "invalid_launch_metadata", "Launch arguments exceed limit");
            return false;
        }
        while (at < command.size() && (command[at] == ' ' || command[at] == '\t')) {
            ++at;
        }
    }

    return true;
}

bool LaunchResolver::parse_posix_arguments(
    std::string_view command,
    std::vector<std::string>& out_args,
    LaunchIssue* out_issue) {
    out_args.clear();
    if (command.size() > kMaxArgStringBytes ||
        command.find('\0') != std::string_view::npos) {
        set_issue(out_issue, "invalid_launch_metadata", "Invalid macOS launch argument string");
        return false;
    }

    size_t at = 0;
    while (at < command.size()) {
        while (at < command.size() &&
               (command[at] == ' ' || command[at] == '\t' ||
                command[at] == '\n' || command[at] == '\r')) {
            ++at;
        }
        if (at >= command.size()) {
            break;
        }

        std::string token;
        bool in_single = false;
        bool in_double = false;
        while (at < command.size()) {
            const char c = command[at];
            if (in_single) {
                if (c == '\'') {
                    in_single = false;
                } else {
                    token.push_back(c);
                }
                ++at;
                continue;
            }
            if (in_double) {
                if (c == '"') {
                    in_double = false;
                    ++at;
                } else if (c == '\\') {
                    if (at + 1 >= command.size()) {
                        set_issue(out_issue, "invalid_launch_metadata", "Unbalanced macOS launch argument quotes");
                        out_args.clear();
                        return false;
                    }
                    const char next = command[at + 1];
                    if (next == '"' || next == '\\' || next == '$' || next == '`' || next == '\n') {
                        if (next != '\n') {
                            token.push_back(next);
                        }
                        at += 2;
                    } else {
                        token.push_back('\\');
                        token.push_back(next);
                        at += 2;
                    }
                } else {
                    token.push_back(c);
                    ++at;
                }
                continue;
            }

            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                break;
            }
            if (c == '\'') {
                in_single = true;
                ++at;
            } else if (c == '"') {
                in_double = true;
                ++at;
            } else if (c == '\\') {
                if (at + 1 >= command.size()) {
                    set_issue(out_issue, "invalid_launch_metadata", "Unbalanced macOS launch argument quotes");
                    out_args.clear();
                    return false;
                }
                if (command[at + 1] != '\n') {
                    token.push_back(command[at + 1]);
                }
                at += 2;
            } else {
                token.push_back(c);
                ++at;
            }
        }

        if (in_single || in_double) {
            set_issue(out_issue, "invalid_launch_metadata", "Unbalanced macOS launch argument quotes");
            out_args.clear();
            return false;
        }

        out_args.push_back(std::move(token));
        if (out_args.size() > kMaxArgCount) {
            out_args.clear();
            set_issue(out_issue, "invalid_launch_metadata", "Launch arguments exceed limit");
            return false;
        }
    }

    return true;
}

bool LaunchResolver::resolve_confined_path(
    const std::filesystem::path& canonical_root,
    std::string_view raw_value,
    const std::filesystem::path* default_path,
    std::filesystem::path& out_path,
    LaunchIssue* out_issue) {
    if (raw_value.empty()) {
        if (default_path != nullptr) {
            out_path = *default_path;
            return true;
        }
        set_issue(out_issue, "invalid_launch_metadata", "Executable path is missing");
        return false;
    }
    if (raw_value.size() > kMaxPathBytes ||
        raw_value.find('\0') != std::string_view::npos) {
        set_issue(out_issue, "invalid_launch_metadata", "Invalid launch path");
        return false;
    }

    std::string path(raw_value);
    std::replace(path.begin(), path.end(), '\\', '/');

    if (path.front() == '/' ||
        (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':') ||
        path.find("://") != std::string::npos) {
        set_issue(
            out_issue,
            "unsafe_launch_path",
            "Absolute executable paths are not accepted from store metadata");
        return false;
    }

    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= path.size()) {
        const size_t slash = path.find('/', pos);
        const std::string_view seg = (slash == std::string::npos)
            ? std::string_view(path).substr(pos)
            : std::string_view(path).substr(pos, slash - pos);
        if (seg == "..") {
            set_issue(out_issue, "unsafe_launch_path", "Launch path escapes the installation");
            return false;
        }
        if (!seg.empty() && seg != ".") {
            parts.emplace_back(seg);
        }
        if (slash == std::string::npos) {
            break;
        }
        pos = slash + 1;
    }

    std::filesystem::path current = canonical_root;
    std::error_code ec;

    for (const std::string& part : parts) {
        std::filesystem::path next_path = current / part;
        const auto st = std::filesystem::symlink_status(next_path, ec);
        const bool exists_entry = !ec && st.type() != std::filesystem::file_type::not_found;
        if (!exists_entry && std::filesystem::is_directory(current, ec)) {
            const std::string part_lower = core::ascii_tolower(part);
            std::vector<std::filesystem::path> matches;
            for (const auto& dir_ent : std::filesystem::directory_iterator(current, ec)) {
                if (core::ascii_tolower(dir_ent.path().filename().string()) == part_lower) {
                    matches.push_back(dir_ent.path());
                }
            }
            if (matches.size() > 1u) {
                set_issue(out_issue, "ambiguous_launch_path", "Multiple case-insensitive matches for a launch path");
                return false;
            }
            if (matches.size() == 1u) {
                next_path = matches[0];
            }
        }

        const auto next_lstat = std::filesystem::symlink_status(next_path, ec);
        if (!ec && std::filesystem::is_symlink(next_lstat)) {
            std::filesystem::path resolved = std::filesystem::canonical(next_path, ec);
            if (ec || !is_path_within_root(resolved, canonical_root)) {
                set_issue(
                    out_issue,
                    "unsafe_launch_path",
                    "Launch path leaves the installation through a symlink");
                return false;
            }
            current = std::move(resolved);
        } else if (!ec && std::filesystem::exists(next_lstat)) {
            std::filesystem::path resolved = std::filesystem::canonical(next_path, ec);
            if (ec || !is_path_within_root(resolved, canonical_root)) {
                set_issue(
                    out_issue,
                    "unsafe_launch_path",
                    "Launch path leaves the installation through a symlink");
                return false;
            }
            current = std::move(resolved);
        } else {
            current = next_path.lexically_normal();
            if (!is_path_within_root(current, canonical_root)) {
                set_issue(out_issue, "unsafe_launch_path", "Launch path escapes the installation");
                return false;
            }
        }
    }

    if (!is_path_within_root(current, canonical_root)) {
        set_issue(out_issue, "unsafe_launch_path", "Launch path escapes the installation");
        return false;
    }

    out_path = std::move(current);
    return true;
}

bool LaunchResolver::inspect_pe_architecture(
    const std::filesystem::path& exe_path,
    LaunchArchitecture& out_arch,
    LaunchIssue* out_issue) {
    out_arch = LaunchArchitecture::Unknown;
    std::vector<uint8_t> head;
    uint64_t file_size = 0;
    if (!read_regular_file_nofollow(exe_path, 64u, head, &file_size) ||
        head.size() < 64u ||
        head[0] != 'M' || head[1] != 'Z') {
        set_issue(
            out_issue,
            "invalid_launch_binary",
            "The declared Windows executable has no supported PE header");
        return false;
    }

    const uint32_t offset = read_u32(head.data() + 0x3C, true);
    if (offset > kMaxPeOffset || static_cast<uint64_t>(offset) + 6u > file_size) {
        set_issue(
            out_issue,
            "invalid_launch_binary",
            "The declared Windows executable has no supported PE header");
        return false;
    }

    std::vector<uint8_t> pe;
    if (!read_file_range_nofollow(exe_path, offset, 6u, pe) ||
        pe.size() < 6u ||
        pe[0] != 'P' || pe[1] != 'E' || pe[2] != '\0' || pe[3] != '\0') {
        set_issue(
            out_issue,
            "invalid_launch_binary",
            "The declared Windows executable has no supported PE header");
        return false;
    }

    const uint16_t machine = read_u16(pe.data() + 4, true);
    switch (machine) {
        case 0x014Cu:
            out_arch = LaunchArchitecture::X86;
            return true;
        case 0x8664u:
            out_arch = LaunchArchitecture::X86_64;
            return true;
        case 0xAA64u:
            out_arch = LaunchArchitecture::Arm64;
            return true;
        case 0xA641u:
            out_arch = LaunchArchitecture::Arm64EC;
            return true;
        default:
            set_issue(
                out_issue,
                "invalid_launch_binary",
                "The declared Windows executable has no supported PE header");
            return false;
    }
}

bool LaunchResolver::inspect_macho(
    const std::filesystem::path& exe_path,
    LaunchArchitecture& out_arch,
    LaunchIssue* out_issue) {
    out_arch = LaunchArchitecture::Unknown;
    std::vector<uint8_t> head;
    uint64_t file_size = 0;
    if (!read_regular_file_nofollow(exe_path, 4096u, head, &file_size) || head.size() < 8u) {
        set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
        return false;
    }

    const uint32_t magic_be = read_u32(head.data(), false);
    std::vector<uint32_t> cpus;

    if (magic_be == 0xCAFEBABEu || magic_be == 0xCAFEBABFu ||
        magic_be == 0xBEBAFECAu || magic_be == 0xBFBAFECAu) {
        const bool little_endian = (magic_be == 0xBEBAFECAu || magic_be == 0xBFBAFECAu);
        const bool wide = (magic_be == 0xCAFEBABFu || magic_be == 0xBFBAFECAu);
        const size_t stride = wide ? 32u : 20u;
        const uint32_t count = read_u32(head.data() + 4, little_endian);
        if (count == 0u || count > kMaxFatSlices || head.size() < 8u + static_cast<size_t>(count) * stride) {
            set_issue(out_issue, "invalid_launch_binary", "Malformed or non-executable Mach-O file");
            return false;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const size_t start = 8u + static_cast<size_t>(i) * stride;
            const uint32_t expected_cpu = read_u32(head.data() + start, little_endian);
            uint64_t slice_offset = 0;
            uint64_t slice_size = 0;
            if (wide) {
                slice_offset = read_u64(head.data() + start + 8, little_endian);
                slice_size = read_u64(head.data() + start + 16, little_endian);
            } else {
                slice_offset = read_u32(head.data() + start + 8, little_endian);
                slice_size = read_u32(head.data() + start + 12, little_endian);
            }
            uint32_t slice_cpu = 0;
            if (!check_macho_slice(
                    exe_path,
                    slice_offset,
                    slice_size,
                    file_size,
                    true,
                    expected_cpu,
                    slice_cpu,
                    out_issue)) {
                return false;
            }
            cpus.push_back(slice_cpu);
        }
    } else {
        uint32_t cpu = 0;
        if (!check_macho_slice(exe_path, 0u, file_size, file_size, false, 0u, cpu, out_issue)) {
            return false;
        }
        cpus.push_back(cpu);
    }

    const bool has_arm64 = std::find(cpus.begin(), cpus.end(), 0x0100000Cu) != cpus.end();
    const bool has_x86_64 = std::find(cpus.begin(), cpus.end(), 0x01000007u) != cpus.end();
    if (has_arm64 && has_x86_64) {
        out_arch = LaunchArchitecture::Universal;
    } else if (has_arm64) {
        out_arch = LaunchArchitecture::Arm64;
    } else if (has_x86_64) {
        out_arch = LaunchArchitecture::X86_64;
    } else {
        set_issue(out_issue, "invalid_launch_binary", "Unsupported Mach-O architecture");
        return false;
    }
    return true;
}

LaunchResolutionResult LaunchResolver::resolve_steam_launches(
    const std::filesystem::path& install_dir,
    LaunchPlatform platform,
    const std::vector<SteamLaunchEntry>& pics_launches,
    const std::vector<std::string>& verified_bundles,
    bool require_executable_permission) {
    LaunchResolutionResult result;

    std::error_code ec;
    const std::filesystem::path canonical_root = std::filesystem::canonical(install_dir, ec);
    if (ec || !std::filesystem::is_directory(canonical_root, ec)) {
        result.launch_issues.push_back(
            {"", "missing_launch_directory", "Installation directory is missing"});
        return result;
    }

    struct FilteredEntry {
        std::string executable;
        std::string arguments;
        std::string working_dir;
        bool primary{false};
        std::string label;
        std::string os_arch;
        bool platform_specific{false};
        std::string source;
    };

    const std::string_view target_os = (platform == LaunchPlatform::MacOS) ? "macos" : "windows";
    std::vector<FilteredEntry> entries;
    for (size_t i = 0; i < pics_launches.size(); ++i) {
        const auto& launch = pics_launches[i];
        std::vector<std::string> systems;
        size_t pos = 0;
        while (pos <= launch.os_list.size()) {
            const size_t comma = launch.os_list.find(',', pos);
            const std::string_view token = (comma == std::string_view::npos)
                ? std::string_view(launch.os_list).substr(pos)
                : std::string_view(launch.os_list).substr(pos, comma - pos);
            const std::string lower = core::ascii_tolower(core::trim(token));
            if (!lower.empty()) {
                systems.push_back(lower);
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
        if (!systems.empty() &&
            std::find(systems.begin(), systems.end(), target_os) == systems.end()) {
            continue;
        }

        const std::string kind = core::ascii_tolower(core::trim(launch.launch_type));
        if (!kind.empty() && kind != "none" && kind != "default" && kind != "option") {
            continue;
        }

        FilteredEntry fe;
        fe.executable = launch.executable;
        fe.arguments = launch.arguments;
        fe.working_dir = launch.working_dir;
        fe.primary = (kind == "default");
        fe.label = launch.description;
        fe.os_arch = launch.os_arch;
        fe.platform_specific = !systems.empty();
        fe.source = "steam:PICS/config/launch/" + std::to_string(i);
        entries.push_back(std::move(fe));
    }

    auto resolve_candidate = [&](const FilteredEntry& entry, LaunchCandidate& out_cand, LaunchIssue& out_issue) -> bool {
        out_issue.source = entry.source;
        std::filesystem::path exe;
        if (!resolve_confined_path(canonical_root, entry.executable, nullptr, exe, &out_issue)) {
            return false;
        }
        const std::filesystem::path declared_parent = exe.parent_path();

        const auto exe_status = std::filesystem::symlink_status(exe, ec);
        if (ec || exe_status.type() == std::filesystem::file_type::not_found) {
            set_issue(&out_issue, "missing_launch_binary", "Declared launch executable is not installed", entry.source);
            return false;
        }

        LaunchArchitecture arch = LaunchArchitecture::Unknown;
        if (platform == LaunchPlatform::MacOS) {
            if (core::ascii_iequals(exe.extension().string(), ".app")) {
                const std::string rel_bundle = exe.lexically_relative(canonical_root).generic_string();
                std::filesystem::path plist_path;
                if (!resolve_confined_path(
                        canonical_root,
                        rel_bundle + "/Contents/Info.plist",
                        nullptr,
                        plist_path,
                        &out_issue)) {
                    return false;
                }
                std::vector<uint8_t> plist_bytes;
                ParsedInfoPlist plist;
                if (!read_regular_file_nofollow(plist_path, kMaxPlistBytes, plist_bytes) ||
                    !parse_info_plist_bytes(plist_bytes, plist)) {
                    set_issue(&out_issue, "invalid_launch_binary", "Application Info.plist is invalid", entry.source);
                    return false;
                }
                if (plist.requires_iphone_os) {
                    set_issue(&out_issue, "unsupported_platform", "This is an iOS application, not a macOS game", entry.source);
                    return false;
                }
                if (plist.bundle_executable.empty() ||
                    plist.bundle_executable == "." ||
                    plist.bundle_executable == ".." ||
                    plist.bundle_executable.find('/') != std::string::npos ||
                    plist.bundle_executable.find('\\') != std::string::npos) {
                    set_issue(&out_issue, "invalid_launch_binary", "Application executable is invalid", entry.source);
                    return false;
                }
                if (!resolve_confined_path(
                        canonical_root,
                        rel_bundle + "/Contents/MacOS/" + plist.bundle_executable,
                        nullptr,
                        exe,
                        &out_issue)) {
                    return false;
                }
            }

            const auto bin_stat = std::filesystem::symlink_status(exe, ec);
            if (ec || !std::filesystem::is_regular_file(bin_stat) ||
                (require_executable_permission && !is_executable_file_permission(exe))) {
                set_issue(&out_issue, "invalid_launch_binary", "The macOS executable is missing or not executable", entry.source);
                return false;
            }
            if (!inspect_macho(exe, arch, &out_issue)) {
                return false;
            }
        } else {
            const auto bin_stat = std::filesystem::symlink_status(exe, ec);
            if (ec || !std::filesystem::is_regular_file(bin_stat)) {
                set_issue(&out_issue, "invalid_launch_binary", "Windows launch entry is not a regular file", entry.source);
                return false;
            }
            if (!inspect_pe_architecture(exe, arch, &out_issue)) {
                return false;
            }
        }

        if (!arch_matches_osarch(entry.os_arch, arch)) {
            set_issue(
                &out_issue,
                "launch_architecture_mismatch",
                "The launch entry refers to a different architecture",
                entry.source);
            return false;
        }

        std::vector<std::string> args;
        if (!entry.arguments.empty()) {
            const bool parsed = (platform == LaunchPlatform::Windows)
                ? parse_windows_arguments(entry.arguments, args, &out_issue)
                : parse_posix_arguments(entry.arguments, args, &out_issue);
            if (!parsed) {
                return false;
            }
        }
        if (contains_command_template(args)) {
            set_issue(
                &out_issue,
                "unsupported_launch_template",
                "Launch entry contains an unresolved command template",
                entry.source);
            return false;
        }

        const std::filesystem::path default_cwd = exe.parent_path();
        (void)declared_parent;
        std::filesystem::path cwd;
        if (!resolve_confined_path(canonical_root, entry.working_dir, &default_cwd, cwd, &out_issue)) {
            return false;
        }
        if (!std::filesystem::is_directory(cwd, ec)) {
            set_issue(&out_issue, "missing_launch_directory", "Declared working directory is not installed", entry.source);
            return false;
        }

        const std::string_view plat_str = to_string(platform);
        std::string rel_exe = exe.lexically_relative(canonical_root).generic_string();
        std::string rel_cwd = cwd.lexically_relative(canonical_root).generic_string();
        if (rel_cwd.empty()) {
            rel_cwd = ".";
        }

        out_cand.id = compute_candidate_id(plat_str, rel_exe, args, rel_cwd);
        out_cand.platform = std::string(plat_str);
        out_cand.architecture = std::string(to_string(arch));
        out_cand.executable = exe.string();
        out_cand.arguments = std::move(args);
        out_cand.working_directory = cwd.string();
        out_cand.source = entry.source;
        out_cand.primary = entry.primary;
        out_cand.label = entry.label.empty() ? exe.filename().string() : entry.label;
        out_cand.installed = true;
        out_cand.verification = "Store launch metadata and binary header verified; execution not yet tested";
        return true;
    };

    struct RankedCandidate {
        LaunchCandidate cand;
        bool platform_specific{false};
    };

    std::vector<RankedCandidate> unique_candidates;
    std::unordered_map<std::string, size_t> id_to_index;

    for (const auto& entry : entries) {
        LaunchCandidate cand;
        LaunchIssue issue;
        if (resolve_candidate(entry, cand, issue)) {
            auto it = id_to_index.find(cand.id);
            if (it != id_to_index.end()) {
                unique_candidates[it->second].cand.primary |= cand.primary;
                unique_candidates[it->second].platform_specific |= entry.platform_specific;
            } else {
                id_to_index.emplace(cand.id, unique_candidates.size());
                unique_candidates.push_back({std::move(cand), entry.platform_specific});
            }
        } else {
            result.launch_issues.push_back(std::move(issue));
        }
    }

    if (unique_candidates.empty() &&
        platform == LaunchPlatform::MacOS &&
        verified_bundles.size() == 1u) {
        FilteredEntry fallback;
        fallback.executable = verified_bundles[0];
        fallback.primary = true;
        fallback.source = "steam:verified-depot-bundle";
        LaunchCandidate cand;
        LaunchIssue issue;
        if (resolve_candidate(fallback, cand, issue)) {
            unique_candidates.push_back({std::move(cand), false});
        } else {
            result.launch_issues.push_back(std::move(issue));
        }
    }

    std::optional<size_t> best_idx;
    auto is_native = [&](const LaunchCandidate& c) -> bool {
        if (platform == LaunchPlatform::MacOS) {
            return c.architecture == "arm64" || c.architecture == "universal";
        }
        return c.architecture == "x86_64" || c.architecture == "arm64ec";
    };

    for (size_t i = 0; i < unique_candidates.size(); ++i) {
        if (!best_idx.has_value()) {
            best_idx = i;
            continue;
        }
        const auto& cur = unique_candidates[i];
        const auto& best = unique_candidates[*best_idx];
        const auto cur_rank = std::tuple<bool, bool, bool>(
            cur.cand.primary, cur.platform_specific, is_native(cur.cand));
        const auto best_rank = std::tuple<bool, bool, bool>(
            best.cand.primary, best.platform_specific, is_native(best.cand));
        // Match Python max(found, key=rank): first max wins on ties (std::max keeps first).
        if (cur_rank > best_rank) {
            best_idx = i;
        }
    }

    result.launch_candidates.reserve(unique_candidates.size());
    for (auto& rc : unique_candidates) {
        result.launch_candidates.push_back(std::move(rc.cand));
    }

    if (best_idx.has_value()) {
        result.installed_variant = result.launch_candidates[*best_idx];
        result.working_directory = result.installed_variant->working_directory;
        result.launch_selection_required = false;
    } else {
        result.launch_selection_required = true;
    }

    return result;
}

} // namespace readysteam::content_provider
