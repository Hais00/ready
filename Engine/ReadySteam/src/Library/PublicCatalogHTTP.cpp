// SPDX-License-Identifier: GPL-3.0-only
#include "Library/PublicCatalogHTTP.hpp"
#include "Core/StringUtils.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <numeric>
#include <unordered_set>

namespace readysteam::library {

namespace {

void append_utf8_codepoint(uint32_t cp, std::string& out) {
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        return;
    }
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string html_decode(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (input[i] != '&') {
            out.push_back(input[i++]);
            continue;
        }
        const size_t semi = input.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 16) {
            out.push_back(input[i++]);
            continue;
        }
        const std::string_view ent = input.substr(i + 1, semi - i - 1);
        if (ent == "amp") {
            out.push_back('&');
        } else if (ent == "lt") {
            out.push_back('<');
        } else if (ent == "gt") {
            out.push_back('>');
        } else if (ent == "quot") {
            out.push_back('"');
        } else if (ent == "apos") {
            out.push_back('\'');
        } else if (ent == "nbsp") {
            out.push_back(' ');
        } else if (ent == "reg") {
            append_utf8_codepoint(0x00AEu, out);
        } else if (ent == "trade") {
            append_utf8_codepoint(0x2122u, out);
        } else if (ent == "copy") {
            append_utf8_codepoint(0x00A9u, out);
        } else if (ent == "ndash") {
            append_utf8_codepoint(0x2013u, out);
        } else if (ent == "mdash") {
            append_utf8_codepoint(0x2014u, out);
        } else if (ent == "lsquo") {
            append_utf8_codepoint(0x2018u, out);
        } else if (ent == "rsquo") {
            append_utf8_codepoint(0x2019u, out);
        } else if (ent == "ldquo") {
            append_utf8_codepoint(0x201Cu, out);
        } else if (ent == "rdquo") {
            append_utf8_codepoint(0x201Du, out);
        } else if (ent == "hellip") {
            append_utf8_codepoint(0x2026u, out);
        } else if (ent.size() >= 2 && ent[0] == '#') {
            uint32_t cp = 0;
            bool ok = false;
            if (ent[1] == 'x' || ent[1] == 'X') {
                if (ent.size() > 2) {
                    const auto* b = ent.data() + 2;
                    const auto* e = ent.data() + ent.size();
                    auto [ptr, ec] = std::from_chars(b, e, cp, 16);
                    ok = (ec == std::errc{} && ptr == e);
                }
            } else {
                const auto* b = ent.data() + 1;
                const auto* e = ent.data() + ent.size();
                auto [ptr, ec] = std::from_chars(b, e, cp, 10);
                ok = (ec == std::errc{} && ptr == e);
            }
            if (ok) {
                append_utf8_codepoint(cp, out);
            } else {
                out.append(input.substr(i, semi - i + 1));
            }
        } else {
            out.append(input.substr(i, semi - i + 1));
        }
        i = semi + 1;
    }
    return out;
}

bool starts_with_icase_at(std::string_view s, size_t pos, std::string_view lit) noexcept {
    if (pos + lit.size() > s.size()) {
        return false;
    }
    return core::ascii_iequals(s.substr(pos, lit.size()), lit);
}

std::string strip_script_and_style(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '<') {
            std::string_view close_tag;
            if (starts_with_icase_at(s, i, "<script") &&
                (i + 7 == s.size() || std::isspace(static_cast<unsigned char>(s[i + 7])) || s[i + 7] == '>')) {
                close_tag = "</script>";
            } else if (starts_with_icase_at(s, i, "<style") &&
                       (i + 6 == s.size() || std::isspace(static_cast<unsigned char>(s[i + 6])) || s[i + 6] == '>')) {
                close_tag = "</style>";
            }
            if (!close_tag.empty()) {
                size_t open_end = s.find('>', i);
                if (open_end != std::string_view::npos) {
                    bool found_close = false;
                    for (size_t j = open_end + 1; j + close_tag.size() <= s.size(); ++j) {
                        if (starts_with_icase_at(s, j, close_tag)) {
                            i = j + close_tag.size();
                            found_close = true;
                            break;
                        }
                    }
                    if (found_close) {
                        continue;
                    }
                }
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}

std::string replace_tags_with_space(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '<') {
            const size_t close = s.find('>', i + 1);
            if (close != std::string_view::npos) {
                out.push_back(' ');
                i = close + 1;
                continue;
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}

std::string replace_break_tags_with_newlines(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '<') {
            const size_t close = s.find('>', i + 1);
            if (close != std::string_view::npos) {
                const std::string_view inner = core::trim(s.substr(i + 1, close - i - 1));
                bool is_break = false;
                if (core::ascii_iequals(inner, "br") || core::ascii_iequals(inner, "br/") ||
                    core::ascii_iequals(inner, "/p") || core::ascii_iequals(inner, "/div")) {
                    is_break = true;
                } else if (inner.size() >= 2 && core::ascii_iequals(inner.substr(0, 2), "br") &&
                           (std::isspace(static_cast<unsigned char>(inner[2])) || inner[2] == '/')) {
                    const std::string_view rest = core::trim(inner.substr(2));
                    if (rest.empty() || rest == "/") {
                        is_break = true;
                    }
                }
                if (is_break) {
                    out.push_back('\n');
                    i = close + 1;
                    continue;
                }
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}

std::optional<uint64_t> scale_decimal_to_bytes(
    std::string_view int_digits,
    std::string_view frac_digits,
    uint64_t factor) noexcept {
    if (int_digits.empty() || factor == 0) {
        return std::nullopt;
    }

    uint64_t int_val = 0;
    {
        const auto* b = int_digits.data();
        const auto* e = b + int_digits.size();
        auto [ptr, ec] = std::from_chars(b, e, int_val);
        if (ec != std::errc{} || ptr != e) {
            return std::nullopt;
        }
    }

    if (int_val > std::numeric_limits<uint64_t>::max() / factor) {
        return std::nullopt;
    }
    uint64_t total = int_val * factor;

    while (!frac_digits.empty() && frac_digits.back() == '0') {
        frac_digits.remove_suffix(1);
    }
    if (!frac_digits.empty()) {
        if (frac_digits.size() > 12) {
            return std::nullopt;
        }
        uint64_t frac_val = 0;
        {
            const auto* b = frac_digits.data();
            const auto* e = b + frac_digits.size();
            auto [ptr, ec] = std::from_chars(b, e, frac_val);
            if (ec != std::errc{} || ptr != e) {
                return std::nullopt;
            }
        }
        uint64_t denom = 1;
        for (size_t k = 0; k < frac_digits.size(); ++k) {
            denom *= 10;
        }
        const uint64_t g = std::gcd(factor, denom);
        const uint64_t factor_rem = factor / g;
        const uint64_t denom_rem = denom / g;
        if ((frac_val % denom_rem) != 0) {
            return std::nullopt;
        }
        const uint64_t q = frac_val / denom_rem;
        if (q > std::numeric_limits<uint64_t>::max() / factor_rem) {
            return std::nullopt;
        }
        const uint64_t frac_bytes = q * factor_rem;
        if (total > std::numeric_limits<uint64_t>::max() - frac_bytes) {
            return std::nullopt;
        }
        total += frac_bytes;
    }

    return total;
}

} // namespace

PublicCatalogHTTP::PublicCatalogHTTP(
    const networking::HttpClient* http_client,
    const core::Logger* logger)
    : owned_http_(logger),
      http_(http_client ? http_client : &owned_http_),
      logger_(logger) {}

std::optional<std::string> PublicCatalogHTTP::normalize_language(std::string_view language) {
    if (language.empty() || language.size() > 32) {
        return std::nullopt;
    }
    for (unsigned char ch : language) {
        if (std::isalpha(ch) == 0 && ch != '_' && ch != '-') {
            return std::nullopt;
        }
    }
    return core::ascii_tolower(language);
}

std::string PublicCatalogHTTP::clean_text(std::string_view value, size_t maximum) {
    if (value.empty() || maximum == 0) {
        return {};
    }
    std::string no_scripts = strip_script_and_style(value);
    std::string no_tags = replace_tags_with_space(no_scripts);
    std::string decoded = html_decode(no_tags);

    std::string filtered;
    filtered.reserve(decoded.size());
    for (char ch : decoded) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        if ((uc < 0x20u || uc == 0x7Fu) && ch != '\n' && ch != '\t') {
            continue;
        }
        filtered.push_back(ch);
    }

    std::string trimmed(core::trim(filtered));
    if (trimmed.size() > maximum) {
        trimmed.resize(maximum);
    }
    return trimmed;
}

std::string PublicCatalogHTTP::clean_language_support(std::string_view value) {
    if (core::trim(value).empty()) {
        return {};
    }
    if (value.size() > 16384) {
        value = value.substr(0, 16384);
    }
    std::string decoded = html_decode(value);
    std::string with_breaks = replace_break_tags_with_newlines(decoded);
    std::string cleaned = clean_text(clean_text(with_breaks, 8192), 8192);

    // Collapse [ \t]+ -> " "
    std::string step1;
    step1.reserve(cleaned.size());
    bool in_hspace = false;
    for (char ch : cleaned) {
        if (ch == ' ' || ch == '\t') {
            if (!in_hspace) {
                step1.push_back(' ');
                in_hspace = true;
            }
        } else {
            in_hspace = false;
            step1.push_back(ch);
        }
    }

    // Remove spaces/tabs immediately before/after '\n'
    std::string step2;
    step2.reserve(step1.size());
    for (size_t i = 0; i < step1.size(); ++i) {
        if (step1[i] == ' ' && ((i + 1 < step1.size() && step1[i + 1] == '\n') ||
                                (!step2.empty() && step2.back() == '\n'))) {
            continue;
        }
        step2.push_back(step1[i]);
    }

    // Remove space before '*', ',', ';'
    std::string step3;
    step3.reserve(step2.size());
    for (size_t i = 0; i < step2.size(); ++i) {
        if (step2[i] == ' ' && i + 1 < step2.size() &&
            (step2[i + 1] == '*' || step2[i + 1] == ',' || step2[i + 1] == ';')) {
            continue;
        }
        step3.push_back(step2[i]);
    }

    return std::string(core::trim(step3));
}

std::string PublicCatalogHTTP::sanitize_content_type(std::string_view value) {
    std::string text = core::ascii_tolower(clean_text(value, 64));
    if (text.empty()) {
        return {};
    }
    for (unsigned char ch : text) {
        if (!std::isalnum(ch) && ch != '_') {
            return {};
        }
    }
    return text;
}

rs_library_kind_t PublicCatalogHTTP::classify_library_kind(std::string_view content_type) noexcept {
    if (content_type == "game") return RS_LIBRARY_KIND_GAME;
    if (content_type == "demo") return RS_LIBRARY_KIND_DEMO;
    if (content_type == "application" || content_type == "software") return RS_LIBRARY_KIND_APPLICATION;
    if (content_type == "dlc") return RS_LIBRARY_KIND_DLC;
    if (content_type == "tool") return RS_LIBRARY_KIND_TOOL;
    if (content_type == "runtime" || content_type == "redistributable") return RS_LIBRARY_KIND_RUNTIME;
    if (content_type == "support" || content_type == "config" || content_type == "driver" ||
        content_type == "hardware" || content_type == "music" || content_type == "video" ||
        content_type == "series" || content_type == "episode" || content_type == "advertising") {
        return RS_LIBRARY_KIND_SUPPORT;
    }
    return RS_LIBRARY_KIND_UNKNOWN;
}

std::string PublicCatalogHTTP::validate_image_url(std::string_view value) {
    if (value.empty() || value.size() > 2048 || value.rfind("https://", 0) != 0) {
        return {};
    }
    if (value.find('#') != std::string_view::npos) {
        return {};
    }
    const size_t host_start = 8;
    const size_t slash = value.find('/', host_start);
    const size_t query = value.find('?', host_start);
    const size_t auth_end = std::min({slash, query, value.size()});
    const std::string_view authority = value.substr(host_start, auth_end - host_start);
    if (authority.empty() ||
        authority.find('@') != std::string_view::npos ||
        authority.find(':') != std::string_view::npos) {
        return {};
    }
    const std::string lower_host = core::ascii_tolower(authority);
    auto ends_with = [&](std::string_view suffix) {
        return lower_host.size() >= suffix.size() &&
               lower_host.compare(lower_host.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (!ends_with(".steamstatic.com") && !ends_with(".steamusercontent.com")) {
        return {};
    }
    return std::string(value);
}

std::optional<uint64_t> PublicCatalogHTTP::parse_minimum_storage_bytes(std::string_view minimum_html) {
    if (minimum_html.empty()) {
        return std::nullopt;
    }
    static constexpr std::string_view kLabels[] = {
        "Hard Disk Space",
        "Hard Drive",
        "Storage",
    };

    for (size_t pos = 0; pos < minimum_html.size(); ++pos) {
        size_t label_len = 0;
        for (std::string_view label : kLabels) {
            if (starts_with_icase_at(minimum_html, pos, label)) {
                label_len = label.size();
                break;
            }
        }
        if (label_len == 0) {
            continue;
        }
        // Ensure word boundary before label if previous char is alphanumeric
        if (pos > 0 && std::isalnum(static_cast<unsigned char>(minimum_html[pos - 1]))) {
            continue;
        }
        size_t p = pos + label_len;
        while (p < minimum_html.size() && std::isspace(static_cast<unsigned char>(minimum_html[p]))) {
            ++p;
        }
        if (p >= minimum_html.size() || minimum_html[p] != ':') {
            continue;
        }
        ++p;
        while (p < minimum_html.size() && std::isspace(static_cast<unsigned char>(minimum_html[p]))) {
            ++p;
        }
        // Optional closing tag like </strong>
        if (p + 2 < minimum_html.size() && minimum_html[p] == '<' && minimum_html[p + 1] == '/') {
            const size_t close = minimum_html.find('>', p + 2);
            if (close != std::string_view::npos) {
                p = close + 1;
                while (p < minimum_html.size() && std::isspace(static_cast<unsigned char>(minimum_html[p]))) {
                    ++p;
                }
            }
        }

        const size_t num_start = p;
        while (p < minimum_html.size() && std::isdigit(static_cast<unsigned char>(minimum_html[p]))) {
            ++p;
        }
        if (p == num_start) {
            continue;
        }
        const std::string_view int_digits = minimum_html.substr(num_start, p - num_start);
        std::string_view frac_digits;
        if (p < minimum_html.size() && (minimum_html[p] == '.' || minimum_html[p] == ',')) {
            const size_t dot_pos = p++;
            const size_t frac_start = p;
            while (p < minimum_html.size() && std::isdigit(static_cast<unsigned char>(minimum_html[p]))) {
                ++p;
            }
            if (p == frac_start) {
                p = dot_pos;
            } else {
                frac_digits = minimum_html.substr(frac_start, p - frac_start);
            }
        }

        while (p < minimum_html.size() && std::isspace(static_cast<unsigned char>(minimum_html[p]))) {
            ++p;
        }

        struct UnitSpec {
            std::string_view suffix;
            uint64_t factor;
        };
        static constexpr UnitSpec kUnits[] = {
            {"GiB", 1073741824ULL},
            {"MiB", 1048576ULL},
            {"TiB", 1099511627776ULL},
            {"GB", 1000000000ULL},
            {"MB", 1000000ULL},
            {"TB", 1000000000000ULL},
        };
        uint64_t matched_factor = 0;
        for (const auto& u : kUnits) {
            if (starts_with_icase_at(minimum_html, p, u.suffix)) {
                const size_t after = p + u.suffix.size();
                if (after == minimum_html.size() ||
                    !std::isalnum(static_cast<unsigned char>(minimum_html[after]))) {
                    matched_factor = u.factor;
                    break;
                }
            }
        }
        if (matched_factor == 0) {
            continue;
        }
        return scale_decimal_to_bytes(int_digits, frac_digits, matched_factor);
    }

    return std::nullopt;
}

CatalogDetailsResult PublicCatalogHTTP::parse_appdetails_json(
    uint32_t app_id,
    std::string_view json_body,
    bool bypass_cache) {
    CatalogDetailsResult res;
    if (app_id == 0 || json_body.empty()) {
        res.error = RS_ERR_INVALID_ARG;
        res.detail_code = "invalid_argument";
        return res;
    }

    nlohmann::json root = nlohmann::json::parse(json_body.begin(), json_body.end(), nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "invalid_json";
        return res;
    }

    const std::string key = std::to_string(app_id);
    auto app_it = root.find(key);
    if (app_it == root.end() || !app_it->is_object()) {
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "invalid_data";
        return res;
    }

    const auto& app = *app_it;
    auto succ_it = app.find("success");
    if (succ_it == app.end() || !succ_it->is_boolean()) {
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "invalid_data";
        return res;
    }
    if (!succ_it->get<bool>()) {
        res.error = RS_ERR_NOT_FOUND;
        res.detail_code = "metadata_not_found";
        return res;
    }

    auto data_it = app.find("data");
    if (data_it == app.end() || !data_it->is_object()) {
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "invalid_data";
        return res;
    }
    const auto& data = *data_it;

    auto steam_appid_it = data.find("steam_appid");
    if (steam_appid_it == data.end() || !steam_appid_it->is_number_unsigned() ||
        steam_appid_it->get<uint64_t>() != app_id) {
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "app_id_mismatch";
        return res;
    }

    auto read_text = [&](const char* field, size_t max_len) -> std::string {
        auto it = data.find(field);
        if (it != data.end() && it->is_string()) {
            return clean_text(it->get_ref<const std::string&>(), max_len);
        }
        return {};
    };

    auto read_string_array = [&](const char* field) -> std::vector<std::string> {
        std::vector<std::string> out;
        auto it = data.find(field);
        if (it == data.end() || !it->is_array()) {
            return out;
        }
        std::unordered_set<std::string> seen;
        for (const auto& item : *it) {
            if (!item.is_string()) {
                continue;
            }
            std::string cleaned = clean_text(item.get_ref<const std::string&>(), 256);
            if (!cleaned.empty() && seen.insert(cleaned).second) {
                out.push_back(std::move(cleaned));
                if (out.size() >= 64) {
                    break;
                }
            }
        }
        return out;
    };

    auto read_desc_object_array = [&](const char* field) -> std::vector<std::string> {
        std::vector<std::string> out;
        auto it = data.find(field);
        if (it == data.end() || !it->is_array()) {
            return out;
        }
        std::unordered_set<std::string> seen;
        for (const auto& item : *it) {
            if (!item.is_object()) {
                continue;
            }
            auto desc_it = item.find("description");
            if (desc_it == item.end() || !desc_it->is_string()) {
                continue;
            }
            std::string cleaned = clean_text(desc_it->get_ref<const std::string&>(), 256);
            if (!cleaned.empty() && seen.insert(cleaned).second) {
                out.push_back(std::move(cleaned));
                if (out.size() >= 64) {
                    break;
                }
            }
        }
        return out;
    };

    auto read_image = [&](const char* field) -> std::string {
        auto it = data.find(field);
        if (it != data.end() && it->is_string()) {
            return validate_image_url(it->get_ref<const std::string&>());
        }
        return {};
    };

    CatalogDetailsModel model;
    model.app_id = app_id;
    model.metadata_complete = true;
    model.client_cache_bypassed = bypass_cache;
    model.store_url = "https://store.steampowered.com/app/" + std::to_string(app_id) + "/";

    model.title = read_text("name", 512);
    model.short_description = read_text("short_description", 8192);
    model.description = read_text("about_the_game", 65536);
    if (model.description.empty()) {
        model.description = model.short_description;
    }
    model.description_unavailable = model.description.empty();
    if (!model.description_unavailable) {
        model.description_source = "public_store";
    }

    model.developers = read_string_array("developers");
    model.publishers = read_string_array("publishers");
    model.genres = read_desc_object_array("genres");
    model.categories = read_desc_object_array("categories");

    if (auto it = data.find("supported_languages"); it != data.end() && it->is_string()) {
        model.supported_languages = clean_language_support(it->get_ref<const std::string&>());
    }

    if (auto it = data.find("release_date"); it != data.end() && it->is_object()) {
        auto d_it = it->find("date");
        if (d_it != it->end() && d_it->is_string()) {
            model.release_date = clean_text(d_it->get_ref<const std::string&>(), 128);
        }
    }

    if (auto it = data.find("platforms"); it != data.end() && it->is_object()) {
        if (auto p = it->find("windows"); p != it->end() && p->is_boolean() && p->get<bool>()) {
            model.platforms_mask |= RS_PLATFORM_MASK_WINDOWS;
        }
        if (auto p = it->find("mac"); p != it->end() && p->is_boolean() && p->get<bool>()) {
            model.platforms_mask |= RS_PLATFORM_MASK_MACOS;
        }
        if (auto p = it->find("linux"); p != it->end() && p->is_boolean() && p->get<bool>()) {
            model.platforms_mask |= RS_PLATFORM_MASK_LINUX;
        }
    }

    if (auto it = data.find("achievements"); it != data.end() && it->is_object()) {
        auto tot = it->find("total");
        if (tot != it->end() && tot->is_number_unsigned()) {
            const uint64_t count = tot->get<uint64_t>();
            if (count <= 100000u) {
                model.achievements_count = static_cast<uint32_t>(count);
            }
        }
    }

    if (auto it = data.find("is_free"); it != data.end() && it->is_boolean()) {
        model.is_free = it->get<bool>();
    }

    model.controller_support = core::ascii_tolower(read_text("controller_support", 64));

    model.content_type = sanitize_content_type(read_text("type", 64));
    if (!model.content_type.empty()) {
        model.library_kind = classify_library_kind(model.content_type);
        model.classification_source = "public_store";
    }
    model.content_info_unavailable =
        model.title.empty() || model.library_kind == RS_LIBRARY_KIND_UNKNOWN;

    auto extract_req_bytes = [&](const char* req_key) -> uint64_t {
        auto it = data.find(req_key);
        if (it == data.end() || !it->is_object()) {
            return 0;
        }
        auto min_it = it->find("minimum");
        if (min_it == it->end() || !min_it->is_string()) {
            return 0;
        }
        return parse_minimum_storage_bytes(min_it->get_ref<const std::string&>()).value_or(0);
    };

    model.windows_min_storage_bytes = extract_req_bytes("pc_requirements");
    model.macos_min_storage_bytes = extract_req_bytes("mac_requirements");

    model.banner_url = read_image("header_image");
    model.hero_url = read_image("background_raw");
    if (model.hero_url.empty()) {
        model.hero_url = read_image("background");
    }
    model.capsule_url = read_image("capsule_imagev5");
    if (model.capsule_url.empty()) {
        model.capsule_url = read_image("capsule_image");
    }

    res.error = RS_OK;
    res.details = std::move(model);
    return res;
}

std::optional<CatalogDetailsModel> PublicCatalogHTTP::get_cached(const std::string& key) const {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = cache_.find(key);
    if (it == cache_.end()) {
        return std::nullopt;
    }
    if (std::chrono::steady_clock::now() - it->second.fetched_at >= kCacheTtl) {
        return std::nullopt;
    }
    return it->second.value;
}

void PublicCatalogHTTP::put_cached(const std::string& key, const CatalogDetailsModel& value) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    if (cache_.size() >= kMaxCachedEntries && cache_.find(key) == cache_.end()) {
        auto oldest = std::min_element(
            cache_.begin(),
            cache_.end(),
            [](const auto& a, const auto& b) {
                return a.second.fetched_at < b.second.fetched_at;
            });
        if (oldest != cache_.end()) {
            cache_.erase(oldest);
        }
    }
    cache_[key] = CacheEntry{std::chrono::steady_clock::now(), value};
}

void PublicCatalogHTTP::clear_cache() {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    cache_.clear();
}

CatalogDetailsResult PublicCatalogHTTP::fetch_details(
    uint32_t app_id,
    std::string_view language,
    bool bypass_cache,
    std::atomic<bool>* cancel_flag) {
    CatalogDetailsResult res;
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }
    if (app_id == 0) {
        res.error = RS_ERR_INVALID_ARG;
        res.detail_code = "invalid_app_id";
        return res;
    }
    const auto norm_lang = normalize_language(language);
    if (!norm_lang.has_value()) {
        res.error = RS_ERR_INVALID_ARG;
        res.detail_code = "invalid_language";
        return res;
    }

    const std::string cache_key = std::to_string(app_id) + ":" + *norm_lang;
    if (!bypass_cache) {
        if (auto cached = get_cached(cache_key)) {
            res.error = RS_OK;
            res.details = std::move(*cached);
            return res;
        }
    }

    // Bounded concurrency semaphore (max 2 concurrent HTTP requests)
    {
        std::unique_lock<std::mutex> lock(sem_mutex_);
        const auto deadline = std::chrono::steady_clock::now() + kRequestTimeout;
        while (in_flight_ >= kMaxConcurrentRequests) {
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                res.error = RS_ERR_CANCELLED;
                res.detail_code = "cancelled";
                return res;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                res.error = RS_ERR_TIMEOUT;
                res.detail_code = "timeout";
                return res;
            }
            sem_cv_.wait_for(lock, std::chrono::milliseconds(50));
        }
        ++in_flight_;
    }

    struct SemGuard {
        std::mutex& m;
        std::condition_variable& cv;
        size_t& count;
        ~SemGuard() {
            {
                std::lock_guard<std::mutex> lock(m);
                if (count > 0) {
                    --count;
                }
            }
            cv.notify_one();
        }
    } sem_guard{sem_mutex_, sem_cv_, in_flight_};

    if (!bypass_cache) {
        if (auto cached = get_cached(cache_key)) {
            res.error = RS_OK;
            res.details = std::move(*cached);
            return res;
        }
    }

    networking::HttpRequest req;
    req.method = networking::HttpRequest::Method::Get;
    req.url = "https://store.steampowered.com/api/appdetails?appids=" +
              std::to_string(app_id) + "&l=" + *norm_lang;
    req.max_response_bytes = kMaxResponseBytes;
    req.connect_timeout = std::chrono::seconds(10);
    req.total_timeout = kRequestTimeout;
    req.follow_redirects = false;
    req.no_cookies = true;
    req.cancel_flag = cancel_flag;
    if (bypass_cache) {
        req.headers.emplace_back("Cache-Control", "no-cache, no-store");
        req.headers.emplace_back("Pragma", "no-cache");
    }

    const networking::HttpResponse http_resp = http_->execute(req);
    if (http_resp.error != RS_OK) {
        res.error = http_resp.error;
        res.detail_code = (http_resp.error == RS_ERR_CANCELLED) ? "cancelled"
                        : (http_resp.error == RS_ERR_TIMEOUT) ? "timeout"
                        : (http_resp.error == RS_ERR_CLOUD_TOO_LARGE) ? "response_too_large"
                        : "metadata_unavailable";
        return res;
    }

    if (http_resp.status_code == 429) {
        res.error = RS_ERR_RATE_LIMITED;
        res.retry_after_sec = std::clamp<uint32_t>(
            http_resp.retry_after_sec == 0 ? 60u : http_resp.retry_after_sec,
            1u,
            3600u);
        res.detail_code = "rate_limited";
        return res;
    }
    if (http_resp.status_code == 404 || http_resp.status_code == 410) {
        res.error = RS_ERR_NOT_FOUND;
        res.detail_code = "metadata_not_found";
        return res;
    }
    if (http_resp.status_code < 200 || http_resp.status_code >= 300) {
        res.error = RS_ERR_NETWORK;
        res.retry_after_sec = http_resp.retry_after_sec > 0
            ? std::clamp<uint32_t>(http_resp.retry_after_sec, 1u, 3600u)
            : 0u;
        res.detail_code = "metadata_unavailable";
        return res;
    }

    std::string_view body_sv(
        reinterpret_cast<const char*>(http_resp.body.data()),
        http_resp.body.size());
    res = parse_appdetails_json(app_id, body_sv, bypass_cache);
    if (res.error == RS_OK && res.details.has_value()) {
        put_cached(cache_key, *res.details);
    }
    return res;
}

} // namespace readysteam::library
