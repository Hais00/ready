// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#if defined(__APPLE__)
#include "ContentProvider/ContentInstall.hpp"
#include "ContentProvider/ChunkAuthorization.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"
#include "../../../../SessionHost/InstallationLease.h"

#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <memory>

namespace {
namespace fs = std::filesystem;
using namespace readysteam;
using namespace readysteam::content;
using namespace readysteam::content_provider;
using JSON = nlohmann::json;

struct Scratch {
    fs::path path;
    Scratch() {
        auto name = (fs::temp_directory_path() / "ready-steam-content-XXXXXX").string();
        REQUIRE(mkdtemp(name.data()) != nullptr);
        path = fs::canonical(name);
    }
    ~Scratch() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

std::string read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

std::string pe(char padding) {
    std::string result(128, padding);
    result.replace(0, 2, "MZ");
    result.replace(60, 4, std::string_view("\x40\0\0\0", 4));
    result.replace(64, 6, std::string_view("PE\0\0\x64\x86", 6));
    return result;
}

struct Fixture {
    Scratch scratch;
    ContentInstallRequest request;
    InstallPlanModel plan;
    DepotManifest manifest;
    std::array<uint8_t, 32> key{};
    std::map<std::string, std::vector<uint8_t>> encoded;
    std::vector<std::string> fetched;
    std::atomic<bool> cancel{false};
    std::atomic<bool> authorized{true};
    int fail_after = -1;
    size_t readers = 1;
    std::mutex fetch_mutex;
    std::function<void(const DepotChunkData&)> on_fetch;
    std::function<rs_error_t(const DepotChunkData&, std::atomic<bool>&)> transfer;
    unsigned manifest_fetches = 0;

    Fixture() {
        request.selection.app_id = 1234;
        request.selection.platform = RS_PLATFORM_WINDOWS;
        request.steam_id = 76561197960265729ull;
        request.profile_id = "11111111-2222-3333-4444-555555555555";
        request.job_id = "11111111-2222-3333-4444-555555555556";
        request.target = scratch.path / "Library/Game";
        request.state_root = scratch.path / "Data";
        REQUIRE(fs::create_directories(request.target));
        REQUIRE(mkdir(request.state_root.c_str(), 0700) == 0);
        bind();
        version(101, 'A');
    }

    void bind() {
        struct stat info{};
        REQUIRE(stat(request.target.c_str(), &info) == 0);
        request.target_inode = static_cast<uint64_t>(info.st_ino);
        request.target_device = static_cast<unsigned int>(info.st_dev);
    }

    void add_file(std::string path, std::string_view data) {
        DepotFileEntry file;
        file.filename = std::move(path);
        file.size = data.size();
        REQUIRE(core::sha1({reinterpret_cast<const uint8_t*>(data.data()), data.size()}, file.sha_content));
        DepotChunkData chunk;
        chunk.sha = file.sha_content;
        chunk.cb_original = static_cast<uint32_t>(data.size());
        auto& payload = encoded[chunk.sha_hex()];
        REQUIRE(ChunkDownloader::encrypt_chunk_for_test(key,
            {reinterpret_cast<const uint8_t*>(data.data()), data.size()}, ChunkDownloader::TestCompression::VZstd, payload));
        chunk.cb_compressed = static_cast<uint32_t>(payload.size());
        file.chunks.push_back(chunk);
        manifest.files.push_back(std::move(file));
    }

    void split_launcher(char padding) { split_executable(pe(padding), 64); }

    void split_executable(std::string_view whole, size_t block) {
        auto& file = manifest.files.front();
        file.chunks.clear();
        for (size_t offset = 0; offset < whole.size(); offset += block) {
            const auto part = whole.substr(offset, block);
            const auto plaintext = std::span(reinterpret_cast<const uint8_t*>(part.data()), part.size());
            DepotChunkData chunk;
            REQUIRE(core::sha1(plaintext, chunk.sha));
            chunk.offset = offset;
            chunk.cb_original = static_cast<uint32_t>(part.size());
            auto& payload = encoded[chunk.sha_hex()];
            REQUIRE(ChunkDownloader::encrypt_chunk_for_test(key, plaintext,
                ChunkDownloader::TestCompression::VZstd, payload));
            chunk.cb_compressed = static_cast<uint32_t>(payload.size());
            file.chunks.push_back(chunk);
        }
    }

    void version(uint64_t version, char padding) {
        manifest = {};
        manifest.depot_id = 1;
        manifest.manifest_gid = version;
        encoded.clear();
        add_file("bin/game.exe", pe(padding));
        add_file("game-data.dat", "stable fixture data");
        plan = {};
        plan.app_id = request.selection.app_id;
        plan.platform = RS_PLATFORM_WINDOWS;
        plan.platform_name = "windows";
        plan.verified = true;
        plan.available = true;
        plan.depots = {{1, request.selection.app_id, version, 400, 400, false}};
        plan.fingerprint_sha256 = DepotSelector::compute_fingerprint(plan.app_id, plan.platform_name,
            plan.branch, plan.language, plan.architecture, plan.depots);
        plan.launch_entries.push_back({"bin/game.exe", "-fixture", "bin", "default", "", "windows", "64"});
        request.expected_fingerprint = plan.fingerprint_sha256;
    }

    ContentInstallResult run(const ContentInstall::Delivery& progress = {}) {
        return ContentInstall::run(request, plan, [&](const SelectedDepot& depot, InstallDepotPayload& output, std::atomic<bool>&) {
            ++manifest_fetches;
            output.selection = depot;
            output.manifest = manifest;
            output.depot_key = key;
            output.max_parallel_fetches = readers;
            output.fetch_chunk = [&](const DepotChunkData& chunk, std::vector<uint8_t>& bytes, std::atomic<bool>& stopped) {
                if (transfer) {
                    const auto status = transfer(chunk, stopped);
                    if (status != RS_OK) return status;
                }
                if (on_fetch) on_fetch(chunk);
                std::lock_guard guard(fetch_mutex);
                if (fail_after >= 0 && static_cast<int>(fetched.size()) >= fail_after) return RS_ERR_NETWORK;
                fetched.push_back(chunk.sha_hex());
                bytes = encoded.at(chunk.sha_hex());
                return RS_OK;
            };
            return RS_OK;
        }, [&] { return authorized.load(); }, progress, cancel);
    }

    fs::path receipt() const {
        return request.state_root / "Profiles" / request.profile_id /
               "Stores/steam/NativeContent/1234/windows/installed.json";
    }
};

TEST_CASE("native Steam content resumes file verification and publishes the pinned Windows edition") {
    Fixture fixture;
    fixture.fail_after = 1;
    const auto interrupted = fixture.run();
    CHECK(interrupted.error == RS_ERR_NETWORK);
    CHECK(fs::is_empty(fixture.request.target));
    CHECK_FALSE(fs::exists(fixture.receipt()));
    fixture.fail_after = -1;
    fixture.fetched.clear();
    const auto resumed = fixture.run();
    INFO(resumed.detail);
    REQUIRE(resumed.error == RS_OK);
    CHECK(fixture.fetched.size() == 1);
    const auto result = JSON::parse(resumed.json);
    CHECK(result["installedVariant"]["architecture"] == "x86_64");
    CHECK(result["installedVariant"]["installationRoot"] == fixture.request.target.generic_string());
    CHECK(result["manifests"]["1"] == "101");
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
    CHECK(JSON::parse(read(fixture.receipt()))["manifestFingerprint"] == fixture.plan.fingerprint_sha256);
    fixture.request.mode = RS_CONTENT_RESOLVE_LAUNCH;
    const auto prior_fetches = fixture.manifest_fetches;
    CHECK(fixture.run().error == RS_OK);
    CHECK(fixture.manifest_fetches == prior_fetches);
    std::ofstream(fixture.request.target / "bin/game.exe", std::ios::app) << "tampered";
    CHECK(fixture.run().error == RS_ERR_CLOUD_INTEGRITY);
}

TEST_CASE("Steam native parallel fetch joins readers and preserves out-of-order verified data") {
    Fixture fixture;
    fixture.split_launcher('A');
    fixture.readers = 8;
    std::mutex lock;
    std::condition_variable cv;
    unsigned arrived = 0;
    bool overlap = false;
    fixture.on_fetch = [&](const DepotChunkData& chunk) {
        if (chunk.cb_original != 64) return;
        std::unique_lock gate(lock);
        ++arrived;
        cv.notify_all();
        if (cv.wait_for(gate, std::chrono::seconds(2), [&] { return arrived == 2; })) overlap = true;
    };
    uint64_t completed = 0, bytes = 0;
    bool monotonic = true;
    const auto result = fixture.run([&](const ContentProgress& p) {
        if (std::string_view(p.phase) != "downloading") return;
        monotonic &= p.completed >= completed && p.network >= bytes && p.completed <= p.total;
        completed = p.completed;
        bytes = p.network;
    });
    REQUIRE(result.error == RS_OK);
    CHECK(overlap);
    CHECK(monotonic);
    CHECK(bytes > 0);
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
}

TEST_CASE("Steam keeps staging digest checks and verifies files again before publication") {
    Fixture fixture;
    fixture.split_launcher('A');
    fixture.readers = 8;
    SUBCASE("a complete set of chunks with a different file digest is refused") {
        fixture.manifest.files.front().sha_content[0] ^= 1;
        CHECK(fixture.run().error == RS_ERR_CLOUD_INTEGRITY);
        CHECK(fs::is_empty(fixture.request.target));
    }
    SUBCASE("a change after writing but before publication is detected") {
        const auto staging = fixture.request.target.parent_path() / (".ready-steam-update-" + fixture.request.job_id);
        bool changed = false;
        const auto result = fixture.run([&](const ContentProgress& update) {
            if (std::string_view(update.phase) != "verifying" || changed) return;
            std::ofstream(staging / "bin/game.exe", std::ios::binary) << pe('B');
            changed = true;
        });
        CHECK(changed);
        CHECK(result.error == RS_ERR_CLOUD_INTEGRITY);
        CHECK(fs::is_empty(fixture.request.target));
    }
}

TEST_CASE("Parallel Steam readers stop together on cancellation or integrity failure") {
    Fixture fixture;
    fixture.split_launcher('A');
    fixture.readers = 8;
    fixture.on_fetch = [&](const DepotChunkData&) { fixture.cancel.store(true); };
    REQUIRE(fixture.run().error == RS_ERR_CANCELLED);
    CHECK(fs::is_empty(fixture.request.target));
    fixture.on_fetch = {};
    fixture.cancel.store(false);
    const auto bad = fixture.manifest.files.front().chunks.front().sha_hex();
    fixture.encoded.at(bad).front() ^= 1;
    CHECK(fixture.run().error != RS_OK);
    CHECK(fs::is_empty(fixture.request.target));
    fixture.encoded.at(bad).front() ^= 1;
    REQUIRE(fixture.run().error == RS_OK);
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
}

TEST_CASE("Steam chunk authorization shares each refresh including errors without waiting for GETs") {
    ChunkAuthorization auth;
    std::atomic<bool> stop{false};
    const auto initial = auth.snapshot();
    unsigned refreshed = 0;
    const auto current = auth.refresh(initial, stop, [&](CDNAuthToken&) {
        ++refreshed;
        return RS_OK;
    });
    CHECK(current != initial);
    CHECK(current->status == RS_OK);
    CHECK(refreshed == 1);

    // Every reader retains its original snapshot while the refresh proceeds.
    // No HTTP traffic, account or real credential is used.
    std::atomic<unsigned> attempts{0};
    std::vector<std::future<ChunkAuthorization::Snapshot>> readers;
    for (unsigned i = 0; i < 12; ++i) {
        readers.push_back(std::async(std::launch::async, [&] {
            return auth.refresh(current, stop, [&](CDNAuthToken&) {
                ++attempts;
                return RS_ERR_NETWORK;
            });
        }));
    }
    for (auto& reader : readers) CHECK(reader.get()->status == RS_ERR_NETWORK);
    CHECK(attempts == 1);
    CHECK(auth.snapshot()->status == RS_ERR_NETWORK);
    CHECK(current->status == RS_OK);
    ChunkAuthorization cancelled;
    stop.store(true);
    const auto snapshot = cancelled.snapshot();
    CHECK(cancelled.refresh(snapshot, stop, [&](CDNAuthToken&) {
        ++attempts;
        return RS_OK;
    }) == snapshot);
    CHECK(attempts == 1);
}

TEST_CASE("Steam chunk readers cancel outstanding requests and preserve the original error") {
    for (auto failure : {RS_ERR_NETWORK, RS_ERR_CANCELLED, RS_ERR_DISCONNECTED, RS_ERR_INTERNAL}) {
        Fixture fixture;
        fixture.split_launcher('A');
        fixture.readers = 2;
        std::atomic<bool> waiting{false}, interrupted{false};
        fixture.transfer = [&](const DepotChunkData& chunk, std::atomic<bool>& stopped) {
            if (chunk.cb_original != 64) return RS_OK;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            if (chunk.offset) {
                waiting = true;
                while (!stopped.load() && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                interrupted = stopped.load();
                return RS_ERR_CANCELLED;
            }
            while (!waiting.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (failure == RS_ERR_CANCELLED) fixture.cancel = true;
            if (failure == RS_ERR_DISCONNECTED) fixture.authorized = false;
            if (failure == RS_ERR_INTERNAL) throw std::bad_alloc();
            return failure == RS_ERR_NETWORK ? failure : RS_OK;
        };
        if (failure == RS_ERR_INTERNAL) {
            CHECK_THROWS_AS(fixture.run(), std::bad_alloc);
        } else {
            CHECK(fixture.run().error == failure);
        }
        CHECK(waiting.load());
        CHECK(interrupted.load());
        CHECK(fixture.cancel.load() == (failure == RS_ERR_CANCELLED));
        CHECK(fs::is_empty(fixture.request.target));
        fixture.transfer = {};
        fixture.cancel = false;
        fixture.authorized = true;
        REQUIRE(fixture.run().error == RS_OK);
    }
}

TEST_CASE("Steam chunk readers stay warm across files and callbacks stay on the installer") {
    Fixture fixture;
    fixture.split_launcher('A');
    fixture.readers = 2;
    auto duplicate = fixture.manifest.files.front();
    duplicate.filename = "bin/second.dat";
    fixture.manifest.files.push_back(std::move(duplicate));
    const auto caller = std::this_thread::get_id();
    std::mutex lock;
    std::condition_variable changed;
    unsigned arrived = 0, reused = 0;
    fixture.on_fetch = [&](const DepotChunkData& chunk) {
        if (chunk.cb_original != 64) return;
        static thread_local unsigned requests = 0;
        std::unique_lock gate(lock);
        if (++requests == 2) ++reused;
        const unsigned target = ++arrived <= 2 ? 2 : 4;
        changed.notify_all();
        if (!changed.wait_for(gate, std::chrono::seconds(3), [&] { return arrived >= target; }))
            throw std::runtime_error("parallel chunk reader was not scheduled");
    };
    bool installer_only = true;
    const auto result = fixture.run([&](const ContentProgress&) {
        installer_only &= caller == std::this_thread::get_id();
    });
    REQUIRE(result.error == RS_OK);
    CHECK(installer_only);
    CHECK(reused == 2);
    CHECK(read(fixture.request.target / "bin/second.dat") == pe('A'));
}

TEST_CASE("Steam native staging resumes only the missing chunks in an interrupted file") {
    Fixture fixture;
    fixture.split_launcher('A');
    fixture.fail_after = 1;
    CHECK(fixture.run().error == RS_ERR_NETWORK);
    CHECK(fs::is_empty(fixture.request.target));
    REQUIRE(fixture.fetched.size() == 1);
    const auto already_fetched = fixture.fetched.front();
    fixture.fetched.clear();
    fixture.fail_after = -1;
    const auto resumed = fixture.run();
    INFO(resumed.detail);
    REQUIRE(resumed.error == RS_OK);
    CHECK(fixture.fetched.size() == 2);
    CHECK(std::find(fixture.fetched.begin(), fixture.fetched.end(), already_fetched) == fixture.fetched.end());
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
}

TEST_CASE("Steam publication recovers before the depot source and refuses an occupied transit name") {
    Fixture fixture;
    const auto state = fixture.receipt().parent_path();
    const auto journal_path = state / "publishing.json";
    const auto parent = fixture.request.target.parent_path();
    const auto staged = parent / (".ready-steam-update-" + fixture.request.job_id);
    const auto transit = parent / (".ready-steam-displaced-" + fixture.request.job_id);
    JSON journal;
    const auto cancelled = fixture.run([&](const ContentProgress& update) {
        if (std::string_view(update.phase) != "publishing") return;
        journal = JSON::parse(read(journal_path));
        fixture.cancel.store(true);
    });
    REQUIRE(cancelled.error == RS_ERR_CANCELLED);
    REQUIRE(journal.is_object());
    CHECK_FALSE(fs::exists(journal_path));
    CHECK(fs::is_empty(fixture.request.target));
    fixture.cancel.store(false);

    journal["method"] = "exclusive";
    std::ofstream(journal_path) << journal.dump();
    REQUIRE(chmod(journal_path.c_str(), 0600) == 0);
    REQUIRE(renamex_np(fixture.request.target.c_str(), transit.c_str(), RENAME_EXCL) == 0);
    REQUIRE(fs::create_directory(fixture.request.target));
    std::ofstream(fixture.request.target / "different-owner-file") << "foreign";
    const auto before_recovery = fixture.manifest_fetches;
    CHECK(fixture.run().detail == "steam_publication_conflict");
    CHECK(read(fixture.request.target / "different-owner-file") == "foreign");
    CHECK(fs::exists(journal_path));
    CHECK(fixture.manifest_fetches == before_recovery);
    REQUIRE(unlink((fixture.request.target / "different-owner-file").c_str()) == 0);
    REQUIRE(rmdir(fixture.request.target.c_str()) == 0);

    const auto restored = fixture.run();
    INFO(restored.detail);
    REQUIRE(restored.error == RS_OK);
    CHECK(fixture.manifest_fetches == before_recovery);
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
    CHECK(fs::is_empty(staged));
    CHECK_FALSE(fs::exists(journal_path));
}

TEST_CASE("Steam replays an already published job before resolving a newer live build") {
    Fixture fixture;
    const auto published = fixture.run();
    REQUIRE(published.error == RS_OK);
    const auto original_pin = fixture.request.expected_fingerprint;
    const auto before = fixture.manifest_fetches;
    fixture.fetched.clear();
    fixture.version(102, 'B');
    fixture.request.expected_fingerprint = original_pin;
    const auto replay = fixture.run();
    INFO(replay.detail);
    REQUIRE(replay.error == RS_OK);
    CHECK(JSON::parse(replay.json) == JSON::parse(published.json));
    CHECK(fixture.manifest_fetches == before);
    CHECK(fixture.fetched.empty());

    ++fixture.request.steam_id;
    CHECK(fixture.run().error == RS_ERR_NOT_AUTHORIZED);
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
}

TEST_CASE("Steam update inspection reads the installed receipt and counts only untracked files") {
    Fixture fixture;
    REQUIRE(fixture.run().error == RS_OK);
    fixture.bind();
    fixture.request.mode = RS_CONTENT_INSPECT_UPDATE;
    fixture.request.job_id = "11111111-2222-3333-4444-555555555571";
    REQUIRE(fs::create_directory(fixture.request.target / "saves"));
    std::ofstream(fixture.request.target / "saves/fixture") << "123456789";
    std::ofstream(fixture.request.target / "local-settings.dat") << "local options";
    const auto before = fixture.manifest_fetches;
    const auto inspected = fixture.run();
    INFO(inspected.detail);
    REQUIRE(inspected.error == RS_OK);
    const auto report = JSON::parse(inspected.json);
    CHECK(report["extraFiles"] == 2);
    CHECK(report["extraBytes"] == 22);
    CHECK(report["manifestFingerprint"] == fixture.request.expected_fingerprint);
    CHECK(fixture.manifest_fetches == before);

    const auto owner = fixture.request.steam_id;
    ++fixture.request.steam_id;
    CHECK(fixture.run().detail == "steam_content_receipt_mismatch");
    fixture.request.steam_id = owner;
    fs::create_symlink("game-data.dat", fixture.request.target / "untracked-alias");
    CHECK(fixture.run().detail == "steam_content_local_conflict");
    CHECK(read(fixture.request.target / "saves/fixture") == "123456789");
}

TEST_CASE("Steam does not move partially staged files to another account when the session changes") {
    Fixture fixture;
    const auto owner = fixture.request.steam_id;
    const auto stopped = fixture.run([&](const ContentProgress& update) {
        if (std::string_view(update.phase) == "downloading" && update.completed > 0) fixture.authorized = false;
    });
    CHECK(stopped.error == RS_ERR_DISCONNECTED);
    CHECK(fs::is_empty(fixture.request.target));
    fixture.authorized = true;
    fixture.fetched.clear();
    ++fixture.request.steam_id;
    CHECK(fixture.run().detail == "steam_content_stage_conflict");
    CHECK(fixture.fetched.empty());
    CHECK_FALSE(fs::exists(fixture.receipt()));

    fixture.request.steam_id = owner;
    const auto resumed = fixture.run();
    REQUIRE(resumed.error == RS_OK);
    CHECK(fixture.fetched.size() == 1);
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
}

TEST_CASE("Steam content refuses wrong entitlement plan, malicious paths, wrong depot IDs and missing chunk ranges") {
    Fixture fixture;
    fixture.authorized = false;
    CHECK(fixture.run().error == RS_ERR_DISCONNECTED);
    CHECK(fixture.manifest_fetches == 0);
    fixture.authorized = true;
    const auto pin = fixture.request.expected_fingerprint;
    fixture.request.expected_fingerprint = std::string(64, '0');
    CHECK(fixture.run().detail == "steam_plan_changed");
    CHECK(fixture.manifest_fetches == 0);
    fixture.request.expected_fingerprint = pin;
    fixture.manifest.manifest_gid = 102;
    CHECK(fixture.run().error == RS_ERR_CLOUD_INTEGRITY);
    fixture.manifest.manifest_gid = 101;
    auto& file = fixture.manifest.files[0];
    const auto safe = file.filename;
    file.filename = "../escape.exe";
    CHECK(fixture.run().detail == "unsafe_manifest_path");
    file.filename = safe;
    file.chunks.front().offset = 1;
    CHECK(fixture.run().detail == "steam_invalid_chunk_ranges");
    CHECK(fs::is_empty(fixture.request.target));
    CHECK(fixture.fetched.empty());
}

TEST_CASE("native Steam updates bind the old receipt, refuse gameplay leases, and keep the original") {
    Fixture fixture;
    REQUIRE(fixture.run().error == RS_OK);
    fixture.bind();
    fixture.request.mode = RS_CONTENT_UPDATE;
    fixture.request.job_id = "11111111-2222-3333-4444-555555555557";
    fixture.request.previous_fingerprint = fixture.request.expected_fingerprint;
    fixture.request.reserved_bytes = 16 * 1024 * 1024;
    fixture.version(102, 'B');
    std::ofstream(fixture.request.target / "fixture-save.dat") << "local data";
    const auto old_fingerprint = fixture.request.previous_fingerprint;
    fixture.request.previous_fingerprint = std::string(64, '0');
    CHECK(fixture.run().detail == "steam_content_receipt_mismatch");
    fixture.request.previous_fingerprint = old_fingerprint;

    int* read_locks = nullptr;
    size_t read_count = 0;
    REQUIRE(ready_installation_read_lease(fixture.request.target.c_str(), (fixture.request.state_root / "InstallLocks").c_str(),
        &read_locks, &read_count) == 0);
    CHECK(fixture.run().error == RS_ERR_BUSY);
    for (size_t i = 0; i < read_count; ++i) close(read_locks[i]);
    free(read_locks);

    std::ofstream(fixture.request.target / "game-data.dat", std::ios::app) << " modified";
    CHECK(fixture.run().detail == "steam_content_local_changes");
    std::ofstream(fixture.request.target / "game-data.dat") << "stable fixture data";
    fixture.fetched.clear();
    const auto installed = fixture.run();
    INFO(installed.detail);
    REQUIRE(installed.error == RS_OK);
    CHECK(fixture.fetched.size() == 1);
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('B'));
    CHECK(read(fixture.request.target / "fixture-save.dat") == "local data");
    const auto backup = fixture.request.target.parent_path() / (".ready-steam-update-" + fixture.request.job_id);
    CHECK(read(backup / "bin/game.exe") == pe('A'));
    CHECK(read(backup / "fixture-save.dat") == "local data");
}

TEST_CASE("Steam publishes a verified native macOS bundle with confined links and launcher permissions") {
    Fixture fixture;
    fixture.request.selection.platform = RS_PLATFORM_MACOS;
    fixture.plan.platform = RS_PLATFORM_MACOS;
    fixture.plan.platform_name = "macOS";
    fixture.plan.fingerprint_sha256 = DepotSelector::compute_fingerprint(fixture.plan.app_id, fixture.plan.platform_name,
        fixture.plan.branch, fixture.plan.language, fixture.plan.architecture, fixture.plan.depots);
    fixture.request.expected_fingerprint = fixture.plan.fingerprint_sha256;
    fixture.plan.launch_entries.clear();
    fixture.manifest.files.clear();
    fixture.encoded.clear();
    const auto source = fs::path(__FILE__).parent_path().parent_path() / "Fixtures/manifests/mock_macho_arm64";
    const auto executable = read(source);
    REQUIRE_FALSE(executable.empty());
    fixture.add_file("Fixture.app/Contents/MacOS/fixture", executable);
    fixture.readers = 4;
    fixture.split_executable(executable, 16);
    const auto installer = std::this_thread::get_id();
    std::atomic<bool> worker_read{false};
    fixture.on_fetch = [&](const DepotChunkData& chunk) {
        if (chunk.cb_original == 16 && std::this_thread::get_id() != installer) worker_read = true;
    };
    fixture.add_file("Fixture.app/Contents/Info.plist",
        R"(<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>fixture</string><key>CFBundlePackageType</key><string>APPL</string></dict></plist>)");
    DepotFileEntry link;
    link.filename = "Fixture.app/Contents/Resources/link";
    link.flags = static_cast<uint32_t>(DepotFileFlag::Symlink);
    link.linktarget = "../MacOS/fixture";
    fixture.manifest.files.push_back(std::move(link));
    const auto installed = fixture.run();
    INFO(installed.detail);
    REQUIRE(installed.error == RS_OK);
    const auto result = JSON::parse(installed.json);
    CHECK(result["installedVariant"]["architecture"] == "arm64");
    CHECK(result["installedVariant"]["platform"] == "macOS");
    CHECK(worker_read.load());
    CHECK(read(fixture.request.target / "Fixture.app/Contents/MacOS/fixture") == executable);
    CHECK(access((fixture.request.target / "Fixture.app/Contents/MacOS/fixture").c_str(), X_OK) == 0);
    CHECK(fs::canonical(fixture.request.target / "Fixture.app/Contents/Resources/link") ==
          fixture.request.target / "Fixture.app/Contents/MacOS/fixture");
}

TEST_CASE("Steam verify and import audit foreign installation without modifying game bytes") {
    Fixture fixture;
    REQUIRE(fs::create_directory(fixture.request.target / "bin"));
    std::ofstream(fixture.request.target / "bin/game.exe", std::ios::binary) << pe('A');
    fixture.request.mode = RS_CONTENT_VERIFY;
    const auto result = fixture.run();
    REQUIRE(result.error == RS_OK);
    CHECK(JSON::parse(result.json)["missingFiles"] == 1);
    CHECK_FALSE(fs::exists(fixture.receipt()));
    std::ofstream(fixture.request.target / "game-data.dat") << "stable fixture data";
    fixture.request.mode = RS_CONTENT_IMPORT;
    const auto imported = fixture.run();
    REQUIRE(imported.error == RS_OK);
    CHECK(JSON::parse(imported.json)["verification"] == "verified");
    CHECK(fs::exists(fixture.receipt()));
    CHECK(fixture.fetched.empty());
    CHECK(read(fixture.request.target / "bin/game.exe") == pe('A'));
}

} // namespace
#endif
