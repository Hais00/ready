// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamVersion.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace readysteam::game_integration {

struct RS_API AbiMethodSpec {
    int32_t slot{0};
    std::string name;
    uint64_t rva{0};
    uint32_t code_bytes{0};
    std::string code_sha256;
};

struct RS_API AbiTableSpec {
    std::string class_name;
    uint64_t vtable_rva{0};
    uint32_t count{0};
    std::vector<AbiMethodSpec> methods;

    const AbiMethodSpec* find_method(int32_t slot) const noexcept;
};

struct RS_API AbiDiagnosticUserSpec {
    uint64_t primary_vtable_rva{0};
    uint64_t secondary_vtable_rva{0};
    uint32_t secondary_offset{0};
    std::vector<uint32_t> field_offsets;
};

struct RS_API AbiImageSpec {
    std::string name;
    std::string sha256;
    int32_t bits{0};
    std::vector<AbiTableSpec> tables;
    std::optional<AbiDiagnosticUserSpec> diagnostic_user;

    const AbiTableSpec* find_table(std::string_view class_name) const noexcept;
};

struct RS_API AbiMap {
    uint32_t schema{0};
    std::string scope;
    std::unordered_map<std::string, std::string> files;
    std::vector<AbiImageSpec> images;

    static bool parse_json(std::string_view json_text, AbiMap& out_map);
    static const std::vector<AbiMap>& built_in_maps();
};

enum class AbiAdmissionError : int32_t {
    Ok = 0,
    InvalidArgument,
    OpenFailed,
    SymlinkOrReparseRejected,
    PathEscapeRejected,
    MetadataUnavailable,
    FileChanged,
    NotPinned,
    ModuleMismatch,
    UnknownClassOrSlot,
    TableMismatch,
    MethodMismatch,
};

struct RS_API AbiBindResult {
    bool table_matches{false};
    bool method_matches{false};
    uintptr_t target_address{0};
    uint32_t setup_hresult{0};
    AbiAdmissionError error{AbiAdmissionError::Ok};
};

// Admits genuine Valve provider binaries by SHA-256 and retains locked/inspected
// file identities to prevent symlink escapes or TOCTOU swaps before/after loading.
class RS_API AbiProviderAdmission final {
public:
    AbiProviderAdmission();
    ~AbiProviderAdmission();

    AbiProviderAdmission(const AbiProviderAdmission&) = delete;
    AbiProviderAdmission& operator=(const AbiProviderAdmission&) = delete;
    AbiProviderAdmission(AbiProviderAdmission&&) noexcept;
    AbiProviderAdmission& operator=(AbiProviderAdmission&&) noexcept;

    static AbiAdmissionError open(
        std::string_view root_dir,
        int32_t bits,
        const std::vector<AbiMap>& maps,
        AbiProviderAdmission& out_admission);

    static AbiAdmissionError open_default(
        std::string_view root_dir,
        int32_t bits,
        AbiProviderAdmission& out_admission);

    AbiAdmissionError validate_stable_files() const noexcept;
    bool matches_loaded_modules(uintptr_t client_module_base) const noexcept;

    const std::string& client_path() const noexcept { return client_path_; }
    const std::string& canonical_root() const noexcept { return canonical_root_; }
    const AbiImageSpec& image() const noexcept { return image_; }
    size_t files_hashed() const noexcept { return files_hashed_; }
    bool is_open() const noexcept;

    // Verifies an in-memory C++ object's vtable pointer and slot target against
    // the admitted image's pinned RVAs (module_base + vtableRVA / method RVA).
    AbiBindResult verify_vtable_method(
        uintptr_t module_base,
        const void* instance,
        std::string_view class_name,
        int32_t slot) const noexcept;

    void close() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string canonical_root_;
    std::string client_path_;
    AbiImageSpec image_;
    size_t files_hashed_{0};
};

class RS_API AbiAdmission final {
public:
    static bool is_valid_sha256_hex(std::string_view hex) noexcept;

    // Computes SHA-256 of a regular non-symlink file (O_NOFOLLOW / no reparse point).
    static AbiAdmissionError compute_file_sha256(
        std::string_view path,
        std::string& out_hex_lower) noexcept;

    // Verifies a single pinned binary (e.g. steamclient.dylib, steam_api64.dll, ReadySteamBootstrap.dll)
    // stays inside allowed_root (if non-empty), is not a symlink/reparse point, and matches SHA-256.
    static AbiAdmissionError verify_pinned_file(
        std::string_view file_path,
        std::string_view expected_sha256_hex,
        std::string_view allowed_root = {}) noexcept;

    static AbiBindResult verify_vtable_method_in_image(
        const AbiImageSpec& image,
        uintptr_t module_base,
        const void* instance,
        std::string_view class_name,
        int32_t slot) noexcept;
};

} // namespace readysteam::game_integration
