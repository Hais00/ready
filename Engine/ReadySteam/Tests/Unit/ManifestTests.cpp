// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "ContentProvider/CDNClient.hpp"
#include "ContentProvider/ChunkDownloader.hpp"
#include "ContentProvider/DepotManifest.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"

#include <nlohmann/json.hpp>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if !defined(_WIN32)
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace {

using namespace readysteam;
using namespace readysteam::content_provider;

std::filesystem::path fixtures_dir() {
    return std::filesystem::path(__FILE__).parent_path().parent_path() / "Fixtures" / "manifests";
}

std::vector<uint8_t> read_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    REQUIRE(ifs.good());
    return std::vector<uint8_t>(
        std::istreambuf_iterator<char>(ifs),
        std::istreambuf_iterator<char>());
}

std::array<uint8_t, 32> test_depot_key() {
    std::array<uint8_t, 32> key{};
    for (size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<uint8_t>(i);
    }
    return key;
}

class TempDirGuard final {
public:
    explicit TempDirGuard(std::string_view prefix) {
        std::array<uint8_t, 8> rnd{};
        REQUIRE(core::random_bytes(rnd));
        path_ = std::filesystem::temp_directory_path() /
                (std::string(prefix) + "-" + core::hex_encode(rnd));
        std::filesystem::create_directories(path_);
        path_ = std::filesystem::canonical(path_);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("DepotManifest parses synthetic plaintext fixture and roundtrips") {
    const auto raw = read_bytes(fixtures_dir() / "sample_plaintext.manifest");
    DepotManifest manifest;
    rs_error_t err = RS_ERR_INTERNAL;
    REQUIRE(DepotManifest::parse(raw, manifest, &err));
    CHECK(err == RS_OK);
    CHECK(manifest.depot_id == 440u);
    CHECK(manifest.manifest_gid == 1234567890123456789ull);
    CHECK_FALSE(manifest.filenames_encrypted);
    REQUIRE(manifest.files.size() == 5u);

    CHECK(manifest.files[0].filename == "assets");
    CHECK(manifest.files[0].is_directory());

    CHECK(manifest.files[1].filename == "assets/readme.txt");
    CHECK_FALSE(manifest.files[1].is_directory());
    REQUIRE(manifest.files[1].chunks.size() == 1u);

    CHECK(manifest.files[2].filename == "bin/game.exe");
    CHECK(manifest.files[2].is_executable());

    CHECK(manifest.files[3].filename == "assets/latest.txt");
    CHECK(manifest.files[3].is_symlink());
    CHECK(manifest.files[3].linktarget == "readme.txt");

    CHECK(manifest.files[4].filename == "config/.hidden");
    CHECK(manifest.files[4].is_hidden());

    std::vector<uint8_t> reserialized;
    REQUIRE(manifest.serialize_for_test(reserialized));

    DepotManifest roundtrip;
    REQUIRE(DepotManifest::parse(reserialized, roundtrip));
    CHECK(roundtrip.depot_id == manifest.depot_id);
    CHECK(roundtrip.manifest_gid == manifest.manifest_gid);
    REQUIRE(roundtrip.files.size() == manifest.files.size());
    CHECK(roundtrip.files[2].chunks[0].sha_hex() == manifest.files[2].chunks[0].sha_hex());
}

TEST_CASE("DepotManifest parses ZIP-wrapped encrypted fixture and decrypts filenames") {
    const auto raw = read_bytes(fixtures_dir() / "sample_encrypted.manifest");
    DepotManifest manifest;
    REQUIRE(DepotManifest::parse(raw, manifest));
    CHECK(manifest.filenames_encrypted);
    REQUIRE(manifest.files.size() == 5u);

    // Wrong key must fail decryption without clearing filenames_encrypted.
    std::array<uint8_t, 32> wrong_key{};
    wrong_key.fill(0xAAu);
    CHECK_FALSE(manifest.decrypt_filenames(wrong_key));
    CHECK(manifest.filenames_encrypted);

    REQUIRE(manifest.decrypt_filenames(test_depot_key()));
    CHECK_FALSE(manifest.filenames_encrypted);

    auto find_file = [&](std::string_view name) -> const DepotFileEntry* {
        for (const auto& f : manifest.files) {
            if (f.filename == name) return &f;
        }
        return nullptr;
    };

    const auto* exe = find_file("bin/game.exe");
    REQUIRE(exe != nullptr);
    CHECK(exe->is_executable());

    const auto* link = find_file("assets/latest.txt");
    REQUIRE(link != nullptr);
    CHECK(link->is_symlink());
    CHECK(link->linktarget == "readme.txt");
}

TEST_CASE("DepotManifest parses Zstd-wrapped manifest and rejects malformed inputs") {
    DepotManifest src;
    src.depot_id = 730u;
    src.manifest_gid = 987654321ull;
    src.filenames_encrypted = true;

    std::string enc_name;
    std::string enc_link;
    const auto key = test_depot_key();
    REQUIRE(DepotManifest::encrypt_name_for_test(key, "game\\cs2.sh", enc_name));
    REQUIRE(DepotManifest::encrypt_name_for_test(key, "bin\\runner.sh", enc_link));

    DepotFileEntry entry;
    entry.filename = enc_name;
    entry.linktarget = enc_link;
    entry.flags = static_cast<uint32_t>(DepotFileFlag::Executable);
    entry.size = 123u;
    src.files.push_back(std::move(entry));

    std::vector<uint8_t> raw_bin;
    REQUIRE(src.serialize_for_test(raw_bin));

    std::vector<uint8_t> zstd_wrapped(ZSTD_compressBound(raw_bin.size()));
    const size_t zsz = ZSTD_compress(
        zstd_wrapped.data(), zstd_wrapped.size(), raw_bin.data(), raw_bin.size(), 3);
    REQUIRE_FALSE(ZSTD_isError(zsz));
    zstd_wrapped.resize(zsz);

    DepotManifest parsed;
    REQUIRE(DepotManifest::parse(zstd_wrapped, parsed));
    REQUIRE(parsed.decrypt_filenames(key));
    REQUIRE(parsed.files.size() == 1u);
    CHECK(parsed.files[0].filename == "game/cs2.sh");
    CHECK(parsed.files[0].linktarget == "bin/runner.sh");

    // Truncated / bad magic rejection
    std::vector<uint8_t> truncated(raw_bin.begin(), raw_bin.begin() + 10);
    DepotManifest bad;
    rs_error_t err = RS_OK;
    CHECK_FALSE(DepotManifest::parse(truncated, bad, &err));
    CHECK(err == RS_ERR_PROTOCOL);

    std::vector<uint8_t> garbage = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01};
    CHECK_FALSE(DepotManifest::parse(garbage, bad, &err));
    CHECK(err == RS_ERR_PROTOCOL);
}

TEST_CASE("CDNClient builds and validates chunk and manifest URLs") {
    CDNServerInfo server;
    server.host = "cache1.steamcontent.com";
    server.vhost = "cdn.steamcontent.com";
    server.https_support = "mandatory";

    const std::string sha = "0123456789ABCDEF0123456789abcdef01234567";
    const std::string chunk_url = CDNClient::build_chunk_url(
        server, 440u, sha, "?token=abc123");
    CHECK(chunk_url == "https://cdn.steamcontent.com/depot/440/chunk/0123456789abcdef0123456789abcdef01234567?token=abc123");

    const std::string manifest_url = CDNClient::build_manifest_url(
        server, 440u, 999999999ull, 54321ull, "token=xyz");
    CHECK(manifest_url == "https://cdn.steamcontent.com/depot/440/manifest/999999999/5/54321?token=xyz");

    CDNServerInfo proxy;
    proxy.vhost = "proxy.example.net";
    proxy.use_as_proxy = true;
    proxy.proxy_request_path_template = "/steam/%host%%path%";
    const std::string proxied_url = CDNClient::build_chunk_url(server, 440u, sha, "", &proxy);
    CHECK(proxied_url == "https://proxy.example.net/steam/cdn.steamcontent.com/depot/440/chunk/0123456789abcdef0123456789abcdef01234567");

    // Reject path injection and malformed SHA-1
    CDNServerInfo evil_host;
    evil_host.host = "bad.host/evil";
    CHECK(CDNClient::build_chunk_url(evil_host, 440u, sha).empty());
    CHECK(CDNClient::build_chunk_url(server, 440u, "not-a-sha").empty());
    CHECK(CDNClient::build_manifest_url(server, 0u, 123ull).empty());
}

TEST_CASE("ChunkDownloader decodes VZa LZMA1, VSZa Zstd, and PKZip chunks with SHA-1 verification") {
    const auto key = test_depot_key();

    SUBCASE("Genuine VZa LZMA1 chunk fixture") {
        const auto enc = read_bytes(fixtures_dir() / "mock_chunk_vza.bin");
        const auto meta_raw = read_bytes(fixtures_dir() / "mock_chunk_vza.meta.json");
        const auto meta = nlohmann::json::parse(meta_raw.begin(), meta_raw.end());

        std::vector<uint8_t> sha_vec;
        REQUIRE(core::hex_decode(meta.at("sha1").get<std::string>(), sha_vec));
        REQUIRE(sha_vec.size() == 20u);

        DepotChunkData chunk;
        std::copy_n(sha_vec.begin(), 20, chunk.sha.begin());
        chunk.crc = meta.at("adler32").get<uint32_t>();
        chunk.cb_original = meta.at("uncompressed_len").get<uint32_t>();
        chunk.cb_compressed = meta.at("compressed_len").get<uint32_t>();

        std::vector<uint8_t> plain;
        REQUIRE(ChunkDownloader::decode_chunk(chunk, enc, key, plain) == RS_OK);
        CHECK(plain.size() == chunk.cb_original);
        const std::string expected_prefix = "ReadySteam synthetic VZip LZMA1 chunk payload!";
        CHECK(std::string_view(reinterpret_cast<const char*>(plain.data()), expected_prefix.size()) ==
              expected_prefix);

        // Corrupt ciphertext -> integrity / protocol failure
        auto corrupt = enc;
        corrupt[corrupt.size() / 2] ^= 0x55u;
        std::vector<uint8_t> dummy;
        CHECK(ChunkDownloader::decode_chunk(chunk, corrupt, key, dummy) != RS_OK);

        // Wrong SHA-1 -> RS_ERR_CLOUD_INTEGRITY
        DepotChunkData wrong_sha = chunk;
        wrong_sha.sha[0] ^= 0x01u;
        CHECK(ChunkDownloader::decode_chunk(wrong_sha, enc, key, dummy) == RS_ERR_CLOUD_INTEGRITY);
    }

    SUBCASE("VSZa, PKZipDeflate, and PKZipStored roundtrips") {
        const std::string text = "Chunk payload repeated data 0123456789abcdef! ";
        std::vector<uint8_t> plain_in;
        for (int i = 0; i < 10; ++i) {
            plain_in.insert(plain_in.end(), text.begin(), text.end());
        }

        std::array<uint8_t, 20> sha{};
        REQUIRE(core::sha1(plain_in, sha));
        const uint32_t adler = static_cast<uint32_t>(
            ::adler32(0L, plain_in.data(), static_cast<uInt>(plain_in.size())));

        for (auto mode : {
                 ChunkDownloader::TestCompression::VZstd,
                 ChunkDownloader::TestCompression::PKZipDeflate,
                 ChunkDownloader::TestCompression::PKZipStored}) {
            std::vector<uint8_t> encrypted;
            REQUIRE(ChunkDownloader::encrypt_chunk_for_test(key, plain_in, mode, encrypted));

            DepotChunkData chunk;
            chunk.sha = sha;
            chunk.crc = adler;
            chunk.cb_original = static_cast<uint32_t>(plain_in.size());
            chunk.cb_compressed = static_cast<uint32_t>(encrypted.size());

            std::vector<uint8_t> decoded;
            CHECK(ChunkDownloader::decode_chunk(chunk, encrypted, key, decoded) == RS_OK);
            CHECK(decoded == plain_in);

            std::array<uint8_t, 32> wrong_key{};
            wrong_key.fill(0xFFu);
            CHECK(ChunkDownloader::decode_chunk(chunk, encrypted, wrong_key, decoded) != RS_OK);
        }
    }
}

TEST_CASE("ChunkDownloader installs multi-chunk files atomically and enforces path confinement") {
    TempDirGuard tmp("readysteam-chunk-dl");
    const auto key = test_depot_key();

    const std::string part_a = "FirstChunkPart--";
    const std::string part_b = "SecondChunkPart!";
    const std::string full_file = part_a + part_b;

    auto make_chunk = [&](std::string_view slice, uint64_t offset, std::vector<uint8_t>& out_enc) {
        std::span<const uint8_t> span(
            reinterpret_cast<const uint8_t*>(slice.data()), slice.size());
        REQUIRE(ChunkDownloader::encrypt_chunk_for_test(
            key, span, ChunkDownloader::TestCompression::VZstd, out_enc));
        DepotChunkData cd;
        REQUIRE(core::sha1(span, cd.sha));
        cd.crc = static_cast<uint32_t>(::adler32(0L, span.data(), static_cast<uInt>(span.size())));
        cd.offset = offset;
        cd.cb_original = static_cast<uint32_t>(span.size());
        cd.cb_compressed = static_cast<uint32_t>(out_enc.size());
        return cd;
    };

    std::vector<uint8_t> enc_a;
    std::vector<uint8_t> enc_b;
    const DepotChunkData chunk_a = make_chunk(part_a, 0u, enc_a);
    const DepotChunkData chunk_b = make_chunk(part_b, part_a.size(), enc_b);

    DepotManifest manifest;
    manifest.depot_id = 440u;
    manifest.manifest_gid = 1u;

    DepotFileEntry dir_entry;
    dir_entry.filename = "bin";
    dir_entry.flags = static_cast<uint32_t>(DepotFileFlag::Directory);
    manifest.files.push_back(dir_entry);

    DepotFileEntry exe_entry;
    exe_entry.filename = "bin/app.bin";
    exe_entry.flags = static_cast<uint32_t>(DepotFileFlag::Executable);
    exe_entry.size = full_file.size();
    exe_entry.chunks = {chunk_b, chunk_a}; // intentionally out-of-order to verify offset writes
    manifest.files.push_back(exe_entry);

    DepotFileEntry link_entry;
    link_entry.filename = "bin/app_link";
    link_entry.flags = static_cast<uint32_t>(DepotFileFlag::Symlink);
    link_entry.linktarget = "app.bin";
    manifest.files.push_back(link_entry);

    ChunkDownloader downloader;
    std::atomic<bool> cancel_flag{false};
    std::vector<ChunkDownloadProgress> progress_events;
    ChunkDownloadSummary summary;

    const rs_error_t rc = downloader.download_manifest_files(
        manifest,
        key,
        tmp.path(),
        [&](const DepotChunkData& c, std::vector<uint8_t>& out, std::atomic<bool>&) -> rs_error_t {
            if (c.sha == chunk_a.sha) {
                out = enc_a;
                return RS_OK;
            }
            if (c.sha == chunk_b.sha) {
                out = enc_b;
                return RS_OK;
            }
            return RS_ERR_NOT_FOUND;
        },
        [&](const ChunkDownloadProgress& p) { progress_events.push_back(p); },
        cancel_flag,
        &summary);

    REQUIRE(rc == RS_OK);
    CHECK(summary.files_written == 1u);
    CHECK(summary.directories_created == 1u);
    CHECK(summary.symlinks_created == 1u);
    CHECK(summary.chunks_decoded == 2u);
    CHECK(summary.bytes_written == full_file.size());
    CHECK_FALSE(progress_events.empty());
    CHECK(progress_events.back().bytes_completed == full_file.size());

    const auto written = read_bytes(tmp.path() / "bin/app.bin");
    CHECK(std::string(written.begin(), written.end()) == full_file);

#if !defined(_WIN32)
    struct stat st{};
    REQUIRE(::lstat((tmp.path() / "bin/app.bin").c_str(), &st) == 0);
    CHECK((st.st_mode & S_IXUSR) != 0);
    CHECK(std::filesystem::is_symlink(tmp.path() / "bin/app_link"));
#endif

    // Cancellation stops cleanly
    cancel_flag.store(true);
    CHECK(downloader.download_manifest_files(
              manifest,
              key,
              tmp.path(),
              [&](const DepotChunkData&, std::vector<uint8_t>&, std::atomic<bool>&) { return RS_OK; },
              nullptr,
              cancel_flag) == RS_ERR_CANCELLED);
    cancel_flag.store(false);

    // Path traversal & escaping symlink rejection
    for (std::string_view bad_path : {"../escape.bin", "/etc/passwd", "C:\\Windows\\evil.exe", "a/../../b"}) {
        std::vector<std::string> parts;
        CHECK_FALSE(ChunkDownloader::is_safe_relative_path(bad_path, parts));
    }

    DepotManifest bad_manifest;
    bad_manifest.depot_id = 440u;
    DepotFileEntry evil_link;
    evil_link.filename = "bin/escape";
    evil_link.flags = static_cast<uint32_t>(DepotFileFlag::Symlink);
    evil_link.linktarget = "../../outside";
    bad_manifest.files.push_back(evil_link);

    CHECK(downloader.download_manifest_files(
              bad_manifest,
              key,
              tmp.path(),
              [&](const DepotChunkData&, std::vector<uint8_t>&, std::atomic<bool>&) { return RS_OK; },
              nullptr,
              cancel_flag) == RS_ERR_PROTOCOL);

#if !defined(_WIN32)
    // Symlinked directory inside install_dir pointing outside must be rejected by O_NOFOLLOW
    TempDirGuard outside("readysteam-outside");
    std::filesystem::create_symlink(outside.path(), tmp.path() / "escaped_dir");
    DepotManifest symlink_dir_manifest;
    DepotFileEntry write_through_link;
    write_through_link.filename = "escaped_dir/pwn.bin";
    write_through_link.size = part_a.size();
    write_through_link.chunks = {chunk_a};
    symlink_dir_manifest.files.push_back(write_through_link);

    CHECK(downloader.download_manifest_files(
              symlink_dir_manifest,
              key,
              tmp.path(),
              [&](const DepotChunkData&, std::vector<uint8_t>& out, std::atomic<bool>&) {
                  out = enc_a;
                  return RS_OK;
              },
              nullptr,
              cancel_flag) == RS_ERR_IO);
    CHECK_FALSE(std::filesystem::exists(outside.path() / "pwn.bin"));
#endif
}
