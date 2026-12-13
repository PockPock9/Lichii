// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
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

    SaveSync::Result Sync(SaveSync::Store& store,
                          std::optional<SaveSync::Choice> choice = std::nullopt,
                          bool may_upload = true) const {
        Activate();
        return SaveSync::SyncTitle(store, TitleId, user, choice, may_upload);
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

TEST_CASE("Save sync asks before another device's save replaces this one",
          "[frontend_common]") {
    using SaveSync::Choice;
    using SaveSync::Outcome;
    Sandbox sandbox;
    SaveSync::FolderStore store{sandbox.root / "cloud"};
    const Device pc{sandbox.root / "pc"};
    const Device mac{sandbox.root / "mac"};
    const auto now = fs::file_time_type::clock::now();
    using std::chrono::minutes;

    // Nothing anywhere yet.
    REQUIRE(pc.Sync(store).outcome == Outcome::NoSave);

    // The PC plays first: its own progress goes up without a question.
    WriteText(pc.AccountSave() / "save.dat", "pc-1", now - minutes{30});
    REQUIRE(pc.Sync(store).outcome == Outcome::Uploaded);
    REQUIRE(pc.Sync(store).outcome == Outcome::UpToDate);

    // The Mac has no save: it is offered the PC's, and nothing changes until it accepts.
    auto result = mac.Sync(store);
    REQUIRE(result.outcome == Outcome::NeedsChoice);
    REQUIRE(result.offer.has_value());
    REQUIRE(result.offer->local_empty);
    REQUIRE_FALSE(result.offer->conflict);
    REQUIRE(result.offer->device == SaveSync::DeviceName());
    REQUIRE(mac.Sync(store, Choice::Later).outcome == Outcome::NeedsChoice);
    REQUIRE_FALSE(fs::exists(mac.AccountSave() / "save.dat"));
    // Accepted: it lands in the Mac's own profile folder.
    REQUIRE(mac.Sync(store, Choice::UseRemote).outcome == Outcome::Downloaded);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-1");
    REQUIRE(mac.Sync(store).outcome == Outcome::UpToDate);

    // The Mac plays on and uploads; the PC is asked, and its replaced save is backed up.
    WriteText(mac.AccountSave() / "save.dat", "mac-2", now - minutes{20});
    WriteText(mac.AccountSave() / "extra" / "slot2.dat", "mac-slot", now - minutes{20});
    REQUIRE(mac.Sync(store).outcome == Outcome::Uploaded);
    result = pc.Sync(store);
    REQUIRE(result.outcome == Outcome::NeedsChoice);
    REQUIRE_FALSE(result.offer->conflict);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "pc-1");
    result = pc.Sync(store, Choice::UseRemote);
    REQUIRE(result.outcome == Outcome::Downloaded);
    REQUIRE_FALSE(result.conflict);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "mac-2");
    REQUIRE(ReadText(pc.AccountSave() / "extra" / "slot2.dat") == "mac-slot");
    REQUIRE(pc.Backups() == 1);

    // Both change: the PC is asked which to keep, with both times. It keeps its own: that is
    // uploaded, the Mac's is backed up, and the Mac is then offered the PC's.
    WriteText(pc.AccountSave() / "save.dat", "pc-3", now - minutes{10});
    WriteText(mac.AccountSave() / "save.dat", "mac-3", now - minutes{5});
    REQUIRE(mac.Sync(store).outcome == Outcome::Uploaded);
    result = pc.Sync(store);
    REQUIRE(result.outcome == Outcome::NeedsChoice);
    REQUIRE(result.offer->conflict);
    REQUIRE(result.offer->remote_modified_ms > result.offer->local_modified_ms);
    result = pc.Sync(store, Choice::KeepLocal);
    REQUIRE(result.outcome == Outcome::Uploaded);
    REQUIRE(result.conflict);
    REQUIRE(pc.Backups() == 2);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "pc-3");
    result = mac.Sync(store);
    REQUIRE(result.outcome == Outcome::NeedsChoice);
    REQUIRE_FALSE(result.offer->conflict);
    REQUIRE(mac.Sync(store, Choice::UseRemote).outcome == Outcome::Downloaded);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-3");

    // Both change again; this time the PC takes the Mac's, backing its own up.
    WriteText(mac.AccountSave() / "save.dat", "mac-4", now - minutes{3});
    REQUIRE(mac.Sync(store).outcome == Outcome::Uploaded);
    WriteText(pc.AccountSave() / "save.dat", "pc-4", now - minutes{1});
    result = pc.Sync(store, Choice::UseRemote);
    REQUIRE(result.outcome == Outcome::Downloaded);
    REQUIRE(result.conflict);
    REQUIRE(pc.Backups() == 3);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "mac-4");
    REQUIRE(pc.Sync(store).outcome == Outcome::UpToDate);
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
    REQUIRE(mac.Sync(store, SaveSync::Choice::UseRemote).outcome == SaveSync::Outcome::Skipped);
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

    // The Mac has nothing: a sync of every game offers both, and downloads neither unasked.
    mac.Activate();
    summary = SaveSync::SyncAll(store, mac.user);
    REQUIRE(summary.downloaded == 0);
    REQUIRE(summary.needs_choice == 2);
    REQUIRE_FALSE(fs::exists(mac.AccountSave() / "save.dat"));
    REQUIRE(mac.Sync(store, SaveSync::Choice::UseRemote).outcome == SaveSync::Outcome::Downloaded);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-game-1");

    // A newer save on the PC for a game the Mac is playing: that game is left out entirely.
    WriteText(pc.AccountSave() / "save.dat", "pc-game-1-v2", now - std::chrono::minutes{5});
    pc.Activate();
    REQUIRE(SaveSync::SyncAll(store, pc.user).uploaded == 1);
    mac.Activate();
    SaveSync::SetRunningTitle(TitleId);
    SCOPE_EXIT {
        SaveSync::SetRunningTitle(0);
    };
    summary = SaveSync::SyncAll(store, mac.user);
    REQUIRE(summary.needs_choice == 1);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-game-1");
    SaveSync::SetRunningTitle(0);
    REQUIRE(SaveSync::SyncAll(store, mac.user).needs_choice == 2);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-game-1");
}

TEST_CASE("Save sync takes WebDAV addresses that keep the password safe", "[frontend_common]") {
    using SaveSync::WebDav::ParseAddress;
    std::string error;

    auto address = ParseAddress(" https://cloud.example.com/remote.php/dav/files/Kim Lee ", error);
    REQUIRE(address.has_value());
    REQUIRE(address->origin == "https://cloud.example.com");
    REQUIRE(address->host == "cloud.example.com");
    REQUIRE(address->path == "/remote.php/dav/files/Kim%20Lee/");

    address = ParseAddress("HTTPS://nas.example.com:5006", error);
    REQUIRE(address.has_value());
    REQUIRE(address->origin == "https://nas.example.com:5006");
    REQUIRE(address->path == "/");

    // Already-escaped paths are kept as typed.
    address = ParseAddress("https://dav.example.com/files/a%20b/?x=1", error);
    REQUIRE(address.has_value());
    REQUIRE(address->path == "/files/a%20b/");

    // Plain http only for a server on this network.
    for (const auto* local : {"http://192.168.1.20:5005/home", "http://10.0.0.2/",
                              "http://172.20.1.1/", "http://localhost:8080/",
                              "http://diskstation:5005/", "http://nas.local/",
                              "http://[fd12::5]:8080/", "http://127.0.0.1/",
                              "http://cafe/", "http://my-nas:5005/", "http://169.254.1.2/"}) {
        INFO(local);
        REQUIRE(ParseAddress(local, error).has_value());
    }
    for (const auto* bad : {"http://cloud.example.com/", "http://8.8.8.8/", "http://172.32.0.1/",
                            "http://134744072/", "http://0x08080808/", "http://010.0.0.1/",
                            "http://192.168.1.1.evil.com/", "http://10.0.0.1x/",
                            "http://[2001:db8::1]/", "http://nas.local.evil.com/",
                            "ftp://nas.local/", "nas.local/dav", "https://user:pw@host/",
                            "https://", "https://host:99999/", "https://host/a/%2E%2E/b"}) {
        INFO(bad);
        error.clear();
        REQUIRE_FALSE(ParseAddress(bad, error).has_value());
        REQUIRE_FALSE(error.empty());
    }
}

TEST_CASE("Save sync sends a WebDAV password only where it was entered", "[frontend_common]") {
    using namespace SaveSync::WebDav;
    Sandbox sandbox;
    const Device pc{sandbox.root / "pc"};
    pc.Activate();
    REQUIRE_FALSE(HasPassword("https://nas.example.com/dav", "kim"));
    REQUIRE(SavePassword("https://NAS.example.com/dav/", "kim", "hunter2").ok);
    REQUIRE(HasPassword("https://nas.example.com/other", "kim"));
    REQUIRE_FALSE(HasPassword("https://evil.example.com/dav", "kim"));
    REQUIRE_FALSE(HasPassword("https://nas.example.com:8443/dav", "kim"));
    REQUIRE_FALSE(HasPassword("https://nas.example.com/dav", "lee"));
    // Never stored in the clear on Windows.
    const auto stored = ReadText(Common::FS::GetEdenPath(EdenPath::ConfigDir) /
                                 "save_sync_webdav.json");
#ifdef _WIN32
    REQUIRE(stored.find("hunter2") == std::string::npos);
#endif
    REQUIRE_FALSE(SavePassword("http://cloud.example.com/", "kim", "x").ok);
    ForgetPassword();
    REQUIRE_FALSE(HasPassword("https://nas.example.com/dav", "kim"));
}

// Runs against a real server only when one is named, for example:
//   LICHII_WEBDAV_TEST_URL=http://127.0.0.1:8765/dav tests "[webdav]"
TEST_CASE("Save sync moves a save between devices through a WebDAV server", "[.][webdav]") {
    using SaveSync::Choice;
    using SaveSync::Outcome;
    const char* url = std::getenv("LICHII_WEBDAV_TEST_URL");
    if (url == nullptr) {
        SKIP("LICHII_WEBDAV_TEST_URL is not set");
    }
    std::string error;
    const auto address = SaveSync::WebDav::ParseAddress(url, error);
    REQUIRE(address.has_value());
    const char* user = std::getenv("LICHII_WEBDAV_TEST_USER");
    const char* password = std::getenv("LICHII_WEBDAV_TEST_PASSWORD");
    SaveSync::WebDavStore store{address->origin, address->path, user ? user : "",
                                password ? password : ""};
    Sandbox sandbox;
    const Device pc{sandbox.root / "pc"};
    const Device mac{sandbox.root / "mac"};
    const auto now = fs::file_time_type::clock::now();

    WriteText(pc.AccountSave() / "save.dat", "pc-1", now - std::chrono::minutes{5});
    WriteText(pc.AccountSave() / "sub dir" / "slot 2.dat", "slot", now - std::chrono::minutes{5});
    REQUIRE(pc.Sync(store).outcome == Outcome::Uploaded);
    REQUIRE(pc.Sync(store).outcome == Outcome::UpToDate);

    std::vector<u64> titles;
    REQUIRE(store.List(titles).ok);
    REQUIRE(std::find(titles.begin(), titles.end(), TitleId) != titles.end());

    REQUIRE(mac.Sync(store).outcome == Outcome::NeedsChoice);
    REQUIRE(mac.Sync(store, Choice::UseRemote).outcome == Outcome::Downloaded);
    REQUIRE(ReadText(mac.AccountSave() / "save.dat") == "pc-1");
    REQUIRE(ReadText(mac.AccountSave() / "sub dir" / "slot 2.dat") == "slot");
}

// Runs against scratch/evil_webdav.py only when it is named, for example:
//   LICHII_WEBDAV_EVIL_URL=http://127.0.0.1:8766 tests "[webdav-evil]"
TEST_CASE("Save sync stays safe against a misbehaving WebDAV server", "[.][webdav-evil]") {
    const char* base = std::getenv("LICHII_WEBDAV_EVIL_URL");
    if (base == nullptr) {
        SKIP("LICHII_WEBDAV_EVIL_URL is not set");
    }
    const auto store = [base](std::string_view mode) {
        std::string error;
        const auto address =
            SaveSync::WebDav::ParseAddress(fmt::format("{}/{}/", base, mode), error);
        REQUIRE(address.has_value());
        return SaveSync::WebDavStore{address->origin, address->path, "kim", "pw"};
    };
    const auto contains = [](const std::string& text, std::string_view part) {
        INFO(text);
        return text.find(part) != std::string::npos;
    };
    std::optional<SaveSync::RemoteMeta> meta;
    std::vector<u64> titles;

    // Redirects are reported, never followed.
    auto redirect = store("redirect");
    auto result = redirect.GetMeta(TitleId, meta);
    REQUIRE_FALSE(result.ok);
    REQUIRE(contains(result.error, "another address"));
    REQUIRE_FALSE(redirect.List(titles).ok);
    REQUIRE_FALSE(redirect.Upload(TitleId, {"h", 1, "pc"}, "data").ok);

    // Oversized replies are cut off, not held in memory.
    auto huge = store("huge");
    REQUIRE_FALSE(huge.GetMeta(TitleId, meta).ok);
    REQUIRE_FALSE(meta.has_value());
    REQUIRE_FALSE(huge.List(titles).ok);
    REQUIRE(titles.empty());

    // A missing parent folder says so.
    auto noparent = store("noparent");
    result = noparent.Upload(TitleId, {"h", 1, "pc"}, "data");
    REQUIRE_FALSE(result.ok);
    REQUIRE(contains(result.error, "doesn't exist"));

    // Damaged information is refused.
    auto damaged = store("damaged");
    result = damaged.GetMeta(TitleId, meta);
    REQUIRE_FALSE(result.ok);
    REQUIRE(contains(result.error, "damaged"));

    // Another device's name is cleaned before the UI shows it.
    auto device = store("device");
    REQUIRE(device.GetMeta(TitleId, meta).ok);
    REQUIRE(meta.has_value());
    REQUIRE(meta->device.size() <= 64);
    REQUIRE(meta->device.find_first_of("<>\n\x07") == std::string::npos);

    // Only well-formed save names are taken from a listing, each once.
    auto badxml = store("badxml");
    REQUIRE(badxml.List(titles).ok);
    REQUIRE(titles == std::vector<u64>{0x0100ABCD12340000, 0x0100ABCD12340001,
                                       0x0100ABCD12340002});

    // A refused password is named as such.
    auto auth = store("auth");
    result = auth.GetMeta(TitleId, meta);
    REQUIRE_FALSE(result.ok);
    REQUIRE(contains(result.error, "user name or password"));

    // A server whose certificate isn't trusted never gets a request, so never the password.
    if (const char* tls = std::getenv("LICHII_WEBDAV_UNTRUSTED_URL")) {
        std::string error;
        const auto address = SaveSync::WebDav::ParseAddress(tls, error);
        REQUIRE(address.has_value());
        SaveSync::WebDavStore untrusted{address->origin, address->path, "kim", "pw"};
        result = untrusted.GetMeta(TitleId, meta);
        REQUIRE_FALSE(result.ok);
        REQUIRE(contains(result.error, "certificate"));
    }
}

TEST_CASE("Save sync refuses damaged save files before allocating for them",
          "[frontend_common]") {
    SaveSync::Snapshot snapshot;
    snapshot.modified_ms = 1234;
    snapshot.files.emplace("account/save.dat", "data");
    const auto blob = SaveSync::PackSnapshot(snapshot);
    REQUIRE(SaveSync::UnpackSnapshot(blob).has_value());

    // A file count the data can't hold: claims 4 billion files in a few bytes.
    auto bad = blob;
    const u32 huge_count = 0xFFFFFFFF;
    std::memcpy(bad.data() + 16, &huge_count, sizeof(huge_count));
    REQUIRE_FALSE(SaveSync::UnpackSnapshot(bad).has_value());

    // A save time far in the future is dropped, not converted.
    auto future = blob;
    const u64 far = ~u64{0} >> 1;
    std::memcpy(future.data() + 8, &far, sizeof(far));
    const auto unpacked = SaveSync::UnpackSnapshot(future);
    REQUIRE(unpacked.has_value());
    REQUIRE(unpacked->modified_ms == 0);

    // Cut short anywhere: refused, never read past the end.
    for (std::size_t size = 0; size < blob.size(); ++size) {
        REQUIRE_FALSE(SaveSync::UnpackSnapshot(std::string_view{blob}.substr(0, size)));
    }
}

TEST_CASE("Save sync keeps the local save when it can't back it up", "[frontend_common]") {
    using SaveSync::Choice;
    using SaveSync::Outcome;
    Sandbox sandbox;
    SaveSync::FolderStore store{sandbox.root / "cloud"};
    const Device pc{sandbox.root / "pc"};
    const Device mac{sandbox.root / "mac"};
    const auto now = fs::file_time_type::clock::now();

    WriteText(mac.AccountSave() / "save.dat", "mac", now - std::chrono::minutes{2});
    REQUIRE(mac.Sync(store).outcome == Outcome::Uploaded);
    WriteText(pc.AccountSave() / "save.dat", "pc", now - std::chrono::minutes{1});

    // Block the backup folder with a file of the same name.
    const auto blocked = pc.root / "data" / "save_sync_backups" / fmt::format("{:016X}", TitleId);
    fs::create_directories(blocked.parent_path());
    std::ofstream{blocked} << "x";

    auto result = pc.Sync(store, Choice::UseRemote);
    REQUIRE(result.outcome == Outcome::Failed);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "pc");
    // Keeping this device's save must back up the other one first, too.
    result = pc.Sync(store, Choice::KeepLocal);
    REQUIRE(result.outcome == Outcome::Failed);
    std::string remote_blob;
    REQUIRE(store.Download(TitleId, remote_blob).ok);
    REQUIRE(SaveSync::UnpackSnapshot(remote_blob)->files.at("account/save.dat") == "mac");

    // Once backups work again, the choice goes through.
    fs::remove(blocked);
    REQUIRE(pc.Sync(store, Choice::UseRemote).outcome == Outcome::Downloaded);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "mac");
    REQUIRE(pc.Backups() == 1);
}

TEST_CASE("Save sync shows no impossible save times from another device", "[frontend_common]") {
    Sandbox sandbox;
    SaveSync::FolderStore store{sandbox.root / "cloud"};
    const auto info = sandbox.root / "cloud" / "Lichii Save Sync" /
                      fmt::format("{:016X}.json", TitleId);
    std::optional<SaveSync::RemoteMeta> meta;
    for (const auto* modified :
         {"\"99999999999999999999\"", "\"-5\"", "9223372036854775807", "\"abc\""}) {
        INFO(modified);
        WriteText(info, fmt::format(R"({{"hash":"h","modified_ms":{},"device":"Mac"}})", modified),
                  fs::file_time_type::clock::now());
        REQUIRE(store.GetMeta(TitleId, meta).ok);
        REQUIRE(meta->modified_ms == 0);
    }
    WriteText(info, R"({"hash":"h","modified_ms":"1700000000000","device":"Mac"})",
              fs::file_time_type::clock::now());
    REQUIRE(store.GetMeta(TitleId, meta).ok);
    REQUIRE(meta->modified_ms == 1700000000000);
}

TEST_CASE("Save sync over the local network keeps saves in the shared folder",
          "[frontend_common]") {
    Sandbox sandbox;
    const auto backend = Settings::values.save_sync_backend.GetValue();
    const auto folder = Settings::values.save_sync_folder.GetValue();
    SCOPE_EXIT {
        Settings::values.save_sync_backend = backend;
        Settings::values.save_sync_folder = folder;
    };
    Settings::values.save_sync_backend = std::string("lan");
    Settings::values.save_sync_folder = std::string();
    std::string error;
    REQUIRE(SaveSync::MakeConfiguredStore(error) == nullptr);
    REQUIRE(!error.empty());

    const auto shared = sandbox.root / "Syncthing";
    Settings::values.save_sync_folder = Common::FS::PathToUTF8String(shared);
    error.clear();
    const auto store = SaveSync::MakeConfiguredStore(error);
    REQUIRE(store != nullptr);
    REQUIRE(store->Where() == Common::FS::PathToUTF8String(shared / "Lichii Save Sync"));
}

TEST_CASE("Save sync uploads a changed save only with the player's OK", "[frontend_common]") {
    using SaveSync::Choice;
    using SaveSync::Outcome;
    Sandbox sandbox;
    SaveSync::FolderStore store{sandbox.root / "cloud"};
    const Device pc{sandbox.root / "pc"};
    const Device mac{sandbox.root / "mac"};
    const auto now = fs::file_time_type::clock::now();
    using std::chrono::minutes;
    constexpr bool Ask = false;
    const auto info = sandbox.root / "cloud" / "Lichii Save Sync" /
                      fmt::format("{:016X}.json", TitleId);

    // A first save waits for the OK, and the store stays empty until it comes.
    WriteText(pc.AccountSave() / "save.dat", "pc-1", now - minutes{30});
    auto result = pc.Sync(store, std::nullopt, Ask);
    REQUIRE(result.outcome == Outcome::UploadPending);
    REQUIRE(result.offer.has_value());
    REQUIRE(result.offer->device.empty());
    REQUIRE(result.offer->local_modified_ms > 0);
    REQUIRE_FALSE(fs::exists(info));
    REQUIRE(pc.Sync(store).outcome == Outcome::Uploaded);
    REQUIRE(mac.Sync(store, Choice::UseRemote).outcome == Outcome::Downloaded);

    // The PC's game rewrote its save on opening; the player says no, so the store keeps the save
    // the Mac has, and the Mac has nothing to take.
    WriteText(pc.AccountSave() / "save.dat", "pc-opened", now - minutes{20});
    const auto stored = ReadText(info);
    result = pc.Sync(store, std::nullopt, Ask);
    REQUIRE(result.outcome == Outcome::UploadPending);
    REQUIRE(result.offer->device == SaveSync::DeviceName());
    REQUIRE(ReadText(info) == stored);
    REQUIRE(mac.Sync(store, std::nullopt, Ask).outcome == Outcome::UpToDate);

    // The Mac plays and sends its progress: the PC's unsent save is now a conflict to choose,
    // never an upload, so the Mac's progress can't be replaced by asking for an upload.
    WriteText(mac.AccountSave() / "save.dat", "mac-2", now - minutes{10});
    REQUIRE(mac.Sync(store).outcome == Outcome::Uploaded);
    result = pc.Sync(store, std::nullopt, Ask);
    REQUIRE(result.outcome == Outcome::NeedsChoice);
    REQUIRE(result.offer->conflict);
    result = pc.Sync(store, std::nullopt, true);
    REQUIRE(result.outcome == Outcome::NeedsChoice);
    REQUIRE(pc.Sync(store, Choice::UseRemote, Ask).outcome == Outcome::Downloaded);
    REQUIRE(ReadText(pc.AccountSave() / "save.dat") == "mac-2");

    // Syncing every game without the OK sends nothing and counts what waits.
    WriteText(pc.AccountSave() / "save.dat", "pc-3", now - minutes{5});
    pc.Activate();
    auto summary = SaveSync::SyncAll(store, pc.user, {}, Ask);
    REQUIRE(summary.upload_pending == 1);
    REQUIRE(summary.uploaded == 0);
    REQUIRE(SaveSync::DescribeSummary(summary).find("not uploaded") != std::string::npos);
    summary = SaveSync::SyncAll(store, pc.user);
    REQUIRE(summary.uploaded == 1);
    REQUIRE(summary.upload_pending == 0);
}
