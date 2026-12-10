// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/uuid.h"
#include "frontend_common/save_sync.h"

namespace {

namespace fs = std::filesystem;
using Common::FS::EdenPath;

constexpr u64 TitleId = 0x0100ABCD12340000;

std::string ReadText(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

void WriteText(const fs::path& path, std::string_view text, fs::file_time_type time) {
    fs::create_directories(path.parent_path());
    {
        std::ofstream file{path, std::ios::binary | std::ios::trunc};
        file << text;
    }
    fs::last_write_time(path, time);
}

/// A device: its own save, config and data folders, and its own profile, as on another computer.
struct Device {
    fs::path root;
    Common::UUID user = Common::UUID::MakeRandom();

    fs::path AccountSave() const {
        const auto id = user.AsU128();
        return root / "save" / "user" / "save" / "0000000000000000" /
               fmt::format("{:016X}{:016X}", id[1], id[0]) / fmt::format("{:016X}", TitleId);
    }

    void Activate() const {
        for (const auto& [path, folder] : {std::pair{EdenPath::EdenDir, "data"},
                                           std::pair{EdenPath::ConfigDir, "config"},
                                           std::pair{EdenPath::SaveDir, "save"}}) {
            fs::create_directories(root / folder);
            Common::FS::SetEdenPath(path, root / folder);
        }
    }

    SaveSync::Result Sync(SaveSync::Store& store) const {
        Activate();
        return SaveSync::SyncTitle(store, TitleId, user);
    }

    std::size_t Backups() const {
        const auto dir = root / "data" / "save_sync_backups" / fmt::format("{:016X}", TitleId);
        std::error_code ec;
        return fs::is_directory(dir, ec)
                   ? static_cast<std::size_t>(std::distance(fs::directory_iterator{dir},
                                                            fs::directory_iterator{}))
                   : 0;
    }
};

struct Sandbox {
    fs::path root = fs::temp_directory_path() /
                    fmt::format("lichii-save-sync-{}", std::random_device{}());
    fs::path original_eden = Common::FS::GetEdenPath(EdenPath::EdenDir);
    fs::path original_config = Common::FS::GetEdenPath(EdenPath::ConfigDir);
    fs::path original_save = Common::FS::GetEdenPath(EdenPath::SaveDir);

    Sandbox() {
        for (const auto& path : {original_eden, original_config, original_save}) {
            std::error_code ec;
            fs::create_directories(path, ec);
        }
        fs::create_directories(root / "cloud");
    }
    ~Sandbox() {
        Common::FS::SetEdenPath(EdenPath::EdenDir, original_eden);
        Common::FS::SetEdenPath(EdenPath::ConfigDir, original_config);
        Common::FS::SetEdenPath(EdenPath::SaveDir, original_save);
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

} // namespace

TEST_CASE("Save sync snapshots pack, unpack and hash consistently", "[frontend_common]") {
    SaveSync::Snapshot snapshot;
    snapshot.files["account/save.dat"] = std::string{"\0\1\2data", 7};
    snapshot.files["account/sub/dir/file.bin"] = "nested";
    snapshot.files["device/settings"] = "";
    snapshot.modified_ms = 1'700'000'000'000;

    const auto blob = SaveSync::PackSnapshot(snapshot);
    const auto unpacked = SaveSync::UnpackSnapshot(blob);
    REQUIRE(unpacked.has_value());
    REQUIRE(unpacked->files == snapshot.files);
    REQUIRE(unpacked->modified_ms == snapshot.modified_ms);
    REQUIRE(SaveSync::HashSnapshot(*unpacked) == SaveSync::HashSnapshot(snapshot));
    REQUIRE(SaveSync::HashSnapshot({}).empty());

    auto changed = snapshot;
    changed.files["account/save.dat"] = "other";
    REQUIRE(SaveSync::HashSnapshot(changed) != SaveSync::HashSnapshot(snapshot));

    // A truncated blob is refused.
    REQUIRE_FALSE(SaveSync::UnpackSnapshot(std::string_view{blob}.substr(0, blob.size() - 1)));
}

TEST_CASE("Save sync refuses paths that leave the save folder", "[frontend_common]") {
    for (const char* name : {"account/../escape", "account/..", "account//x", "account/",
                             "device/./x", "/etc/passwd", "account/C:/x", "account\\..\\x",
                             "other/file", "../account/x"}) {
        SaveSync::Snapshot snapshot;
        snapshot.files[name] = "x";
        INFO(name);
        REQUIRE_FALSE(SaveSync::UnpackSnapshot(SaveSync::PackSnapshot(snapshot)));
    }
}

TEST_CASE("Save sync moves a save between devices and keeps the newest on conflict",
          "[frontend_common]") {
    Sandbox sandbox;
    SaveSync::FolderStore store{sandbox.root / "cloud"};
    const Device pc{sandbox.root / "pc"};
    const Device mac{sandbox.root / "mac"};
    const auto now = fs::file_time_type::clock::now();
    using std::chrono::minutes;

    // Nothing anywhere yet.
    REQUIRE(pc.Sync(store).outcome == SaveSync::Outcome::NoSave);

    // The PC plays first and uploads.
    WriteText(pc.AccountSave() / "save.dat", "pc-1", now - minutes{30});
    REQUIRE(pc.Sync(store).outcome == SaveSync::Outcome::Uploaded);
    REQUIRE(pc.Sync(store).outcome == SaveSync::Outcome::UpToDate);

    // The Mac, with a different profile id, gets it in its own profile's folder.
    REQUIRE(mac.Sync(store).outcome == SaveSync::Outcome::Downloaded);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-1");
    REQUIRE(mac.Sync(store).outcome == SaveSync::Outcome::UpToDate);

    // The Mac plays on: its save goes up, and the PC takes it without a conflict.
    WriteText(mac.AccountSave() / "save.dat", "mac-2", now - minutes{20});
    WriteText(mac.AccountSave() / "extra" / "slot2.dat", "mac-slot", now - minutes{20});
    REQUIRE(mac.Sync(store).outcome == SaveSync::Outcome::Uploaded);
    auto result = pc.Sync(store);
    REQUIRE(result.outcome == SaveSync::Outcome::Downloaded);
    REQUIRE_FALSE(result.conflict);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "mac-2");
    REQUIRE(ReadText(pc.AccountSave() / "extra" / "slot2.dat") == "mac-slot");
    // The PC's replaced save was backed up.
    REQUIRE(pc.Backups() == 1);

    // Both change before syncing; the Mac's change is newer, so it wins on both devices.
    WriteText(pc.AccountSave() / "save.dat", "pc-3-older", now - minutes{10});
    WriteText(mac.AccountSave() / "save.dat", "mac-3-newer", now - minutes{5});
    REQUIRE(mac.Sync(store).outcome == SaveSync::Outcome::Uploaded);
    result = pc.Sync(store);
    REQUIRE(result.outcome == SaveSync::Outcome::Downloaded);
    REQUIRE(result.conflict);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "mac-3-newer");
    REQUIRE(pc.Backups() == 2);

    // Both change again; this time the PC's is newer: it is uploaded, the other is backed up.
    WriteText(mac.AccountSave() / "save.dat", "mac-4-older", now - minutes{3});
    REQUIRE(mac.Sync(store).outcome == SaveSync::Outcome::Uploaded);
    WriteText(pc.AccountSave() / "save.dat", "pc-4-newer", now - minutes{1});
    result = pc.Sync(store);
    REQUIRE(result.outcome == SaveSync::Outcome::Uploaded);
    REQUIRE(result.conflict);
    REQUIRE(pc.Backups() == 3);
    REQUIRE(mac.Sync(store).outcome == SaveSync::Outcome::Downloaded);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-4-newer");
}

TEST_CASE("Save sync keeps the local save while a sync app is still copying",
          "[frontend_common]") {
    Sandbox sandbox;
    SaveSync::FolderStore store{sandbox.root / "cloud"};
    const Device pc{sandbox.root / "pc"};
    const Device mac{sandbox.root / "mac"};
    const auto now = fs::file_time_type::clock::now();

    WriteText(pc.AccountSave() / "save.dat", "pc-1", now - std::chrono::minutes{10});
    REQUIRE(pc.Sync(store).outcome == SaveSync::Outcome::Uploaded);
    WriteText(mac.AccountSave() / "save.dat", "mac-old", now - std::chrono::hours{10});

    // The information has arrived but the blob is still the previous one.
    const auto blob_path = sandbox.root / "cloud" / "Lichii Save Sync" /
                           fmt::format("{:016X}.lsave", TitleId);
    SaveSync::Snapshot stale;
    stale.files["account/save.dat"] = "stale";
    {
        std::ofstream file{blob_path, std::ios::binary | std::ios::trunc};
        file << SaveSync::PackSnapshot(stale);
    }
    REQUIRE(mac.Sync(store).outcome == SaveSync::Outcome::Skipped);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "mac-old");
}

TEST_CASE("Save sync of every game finds old saves and leaves the running game alone",
          "[frontend_common]") {
    Sandbox sandbox;
    SaveSync::FolderStore store{sandbox.root / "cloud"};
    const Device pc{sandbox.root / "pc"};
    const Device mac{sandbox.root / "mac"};
    const auto now = fs::file_time_type::clock::now();
    constexpr u64 OtherTitle = 0x0100FFFF00000000;

    // Two games already saved on the PC before sync was turned on; one has a device save.
    WriteText(pc.AccountSave() / "save.dat", "pc-game-1", now - std::chrono::hours{2});
    WriteText(sandbox.root / "pc" / "save" / "user" / "save" / "0000000000000000" /
                  std::string(32, '0') / fmt::format("{:016X}", OtherTitle) / "device.dat",
              "pc-game-2", now - std::chrono::hours{1});

    pc.Activate();
    auto summary = SaveSync::SyncAll(store, pc.user);
    REQUIRE(summary.uploaded == 2);
    REQUIRE(summary.failed == 0);
    REQUIRE(SaveSync::LastStatus().has_value());

    // The Mac has nothing: a sync of every game brings both, though neither was started there.
    mac.Activate();
    summary = SaveSync::SyncAll(store, mac.user);
    REQUIRE(summary.downloaded == 2);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-game-1");

    // A newer save on the PC for a game the Mac is playing: the Mac's save is not touched.
    WriteText(pc.AccountSave() / "save.dat", "pc-game-1-v2", now - std::chrono::minutes{5});
    pc.Activate();
    REQUIRE(SaveSync::SyncAll(store, pc.user).uploaded == 1);
    mac.Activate();
    SaveSync::SetRunningTitle(TitleId);
    SCOPE_EXIT {
        SaveSync::SetRunningTitle(0);
    };
    summary = SaveSync::SyncAll(store, mac.user);
    REQUIRE(summary.downloaded == 0);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-game-1");
    SaveSync::SetRunningTitle(0);
    REQUIRE(SaveSync::SyncAll(store, mac.user).downloaded == 1);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-game-1-v2");
}
