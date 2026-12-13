// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <atomic>
#include <cctype>
#include <mutex>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <cstdlib>
#else
#include <unistd.h>
#endif

#include "common/cityhash.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "frontend_common/save_sync.h"

namespace SaveSync {

namespace {

namespace FS = Common::FS;
namespace fs = std::filesystem;

constexpr std::string_view Magic{"LSAVE1\0\0", 8};
constexpr std::string_view AccountPrefix = "account/";
constexpr std::string_view DevicePrefix = "device/";
constexpr std::size_t BackupsKept = 10;
/// Far more files than any game's save has; bounds what a damaged or hostile blob can make
/// Lichii allocate.
constexpr u32 MaxSnapshotFiles = 65536;
/// Save times beyond this (year 2255) are damaged: they would overflow the clock conversions.
constexpr u64 MaxModifiedMs = u64{1} << 43;

// One sync at a time: the boot-time sync of the next game must not race the upload of the last.
std::mutex sync_mutex;

std::atomic<u64> running_title{0};

std::mutex status_mutex;
std::optional<Status> last_status;

void RecordStatus(std::string text, bool failed) {
    std::scoped_lock lock{status_mutex};
    last_status = Status{
        .time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count(),
        .text = std::move(text),
        .failed = failed,
    };
}

/// Adds the 16-hex-digit subfolder names of dir as program ids.
void AddTitleFolders(std::vector<u64>& out, const fs::path& dir) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator{dir, ec}) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto name = FS::PathToUTF8String(entry.path().filename());
        if (name.size() != 16 ||
            !std::ranges::all_of(name, [](char c) { return std::isxdigit(
                                                        static_cast<unsigned char>(c)) != 0; })) {
            continue;
        }
        // Only folders with files count: Lichii can leave empty ones behind.
        bool has_files = false;
        for (auto it = fs::recursive_directory_iterator{entry.path(), ec};
             !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
            if (it->is_regular_file(ec)) {
                has_files = true;
                break;
            }
        }
        if (has_files) {
            out.push_back(std::stoull(name, nullptr, 16));
        }
    }
}

std::string TitleName(u64 title_id) {
    return fmt::format("{:016X}", title_id);
}

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

s64 ToUnixMs(fs::file_time_type time) {
    // clock_cast is missing from some standard libraries; offset through "now" instead.
    const auto system = std::chrono::system_clock::now() +
                        std::chrono::duration_cast<std::chrono::system_clock::duration>(
                            time - fs::file_time_type::clock::now());
    return std::chrono::duration_cast<std::chrono::milliseconds>(system.time_since_epoch())
        .count();
}

fs::file_time_type FromUnixMs(s64 unix_ms) {
    const auto system = std::chrono::system_clock::time_point{std::chrono::milliseconds{unix_ms}};
    return fs::file_time_type::clock::now() +
           std::chrono::duration_cast<fs::file_time_type::duration>(
               system - std::chrono::system_clock::now());
}

struct LocalDirs {
    fs::path account;
    fs::path device;
};

/// Where this device keeps the game's account save for the user and its device save.
std::optional<LocalDirs> FindLocalDirs(u64 title_id, const Common::UUID& user) {
    const auto& save_root = FS::GetEdenPath(FS::EdenPath::SaveDir);
    std::error_code ec;
    fs::create_directories(save_root, ec);
    FileSys::RealVfsFilesystem vfs;
    const auto vfs_root =
        vfs.OpenDirectory(FS::PathToUTF8String(save_root), FileSys::OpenMode::Read);
    if (vfs_root == nullptr) {
        return std::nullopt;
    }
    const auto account = FileSys::SaveDataFactory::GetFullPath(
        title_id, vfs_root, FileSys::SaveDataSpaceId::User, FileSys::SaveDataType::Account,
        title_id, user.AsU128(), 0);
    const auto device = FileSys::SaveDataFactory::GetFullPath(
        title_id, vfs_root, FileSys::SaveDataSpaceId::User, FileSys::SaveDataType::Device,
        title_id, u128{}, 0);
    return LocalDirs{
        .account = FS::ConcatPathSafe(save_root, account),
        .device = FS::ConcatPathSafe(save_root, device),
    };
}

bool ReadWholeFile(const fs::path& path, std::string& out) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    return !file.bad();
}

bool WriteWholeFile(const fs::path& path, std::string_view data) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    if (!file) {
        return false;
    }
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(file);
}

bool AddDirectory(Snapshot& snapshot, const fs::path& dir, std::string_view prefix) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return true;
    }
    for (auto it = fs::recursive_directory_iterator{dir, ec};
         !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
        // Links could point outside the save folder: only the save's own files are synced.
        if (it->is_symlink(ec) || !it->is_regular_file(ec)) {
            continue;
        }
        const auto relative = fs::relative(it->path(), dir, ec);
        if (ec) {
            return false;
        }
        std::string contents;
        if (!ReadWholeFile(it->path(), contents)) {
            LOG_ERROR(Frontend, "Save sync could not read {}", FS::PathToUTF8String(it->path()));
            return false;
        }
        snapshot.modified_ms =
            std::max(snapshot.modified_ms, ToUnixMs(fs::last_write_time(it->path(), ec)));
        // The same names on every platform: '/' separated.
        auto name = FS::PathToUTF8String(relative);
        std::ranges::replace(name, '\\', '/');
        snapshot.files.emplace(std::string{prefix} + name, std::move(contents));
    }
    return !ec;
}

std::optional<Snapshot> ReadLocal(const LocalDirs& dirs) {
    Snapshot snapshot;
    if (!AddDirectory(snapshot, dirs.account, AccountPrefix) ||
        !AddDirectory(snapshot, dirs.device, DevicePrefix)) {
        return std::nullopt;
    }
    return snapshot;
}

/// Path components a synced save may use: no roots, drive letters, "." or "..".
bool IsSafeRelativePath(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.find('\\') != std::string_view::npos ||
        path.find(':') != std::string_view::npos || path.find('\0') != std::string_view::npos) {
        return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = std::min(path.find('/', start), path.size());
        const auto part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        start = end + 1;
    }
    return true;
}

/// Replaces one save folder with the snapshot's files under prefix. Builds the new folder
/// beside it first, so a failure leaves the old save in place.
bool ReplaceDirectory(const fs::path& target, const Snapshot& snapshot, std::string_view prefix) {
    std::error_code ec;
    auto staging = target;
    staging += ".lsync-new";
    auto previous = target;
    previous += ".lsync-old";
    fs::remove_all(staging, ec);
    fs::remove_all(previous, ec);
    if (!fs::create_directories(staging, ec) && ec) {
        return false;
    }
    for (const auto& [name, contents] : snapshot.files) {
        if (!name.starts_with(prefix)) {
            continue;
        }
        const auto relative = name.substr(prefix.size());
        const auto path = staging / FS::ToU8String(relative);
        if (!WriteWholeFile(path, contents)) {
            fs::remove_all(staging, ec);
            return false;
        }
        // Keep the save's own age: a fresh time would make a downloaded save look newer than
        // a later change on another device, and win a conflict it should lose.
        if (snapshot.modified_ms > 0) {
            fs::last_write_time(path, FromUnixMs(snapshot.modified_ms), ec);
        }
    }
    const bool had_previous = fs::exists(target, ec);
    if (had_previous) {
        fs::rename(target, previous, ec);
        if (ec) {
            fs::remove_all(staging, ec);
            return false;
        }
    }
    fs::create_directories(target.parent_path(), ec);
    fs::rename(staging, target, ec);
    if (ec) {
        // Put the old save back.
        if (had_previous) {
            std::error_code restore_ec;
            fs::rename(previous, target, restore_ec);
        }
        fs::remove_all(staging, ec);
        return false;
    }
    fs::remove_all(previous, ec);
    return true;
}

bool HasPrefix(const Snapshot& snapshot, std::string_view prefix) {
    return std::ranges::any_of(snapshot.files,
                               [prefix](const auto& file) { return file.first.starts_with(prefix); });
}

/// Writes the snapshot over the local save. A part the snapshot doesn't have (a device save the
/// other device never made) is left alone.
bool ApplyLocal(const LocalDirs& dirs, const Snapshot& snapshot) {
    if (HasPrefix(snapshot, AccountPrefix) &&
        !ReplaceDirectory(dirs.account, snapshot, AccountPrefix)) {
        return false;
    }
    if (HasPrefix(snapshot, DevicePrefix) &&
        !ReplaceDirectory(dirs.device, snapshot, DevicePrefix)) {
        return false;
    }
    return true;
}

// --- Sync state: the hash each game's save had when it last matched the store. ---

fs::path StatePath() {
    return FS::GetEdenPath(FS::EdenPath::ConfigDir) / "save_sync_state.json";
}

std::string StateKey(u64 title_id, const Common::UUID& user) {
    return TitleName(title_id) + "-" + user.RawString();
}

nlohmann::json LoadState() {
    std::string text;
    if (!ReadWholeFile(StatePath(), text)) {
        return nlohmann::json::object();
    }
    auto json = nlohmann::json::parse(text, nullptr, false);
    return json.is_object() ? json : nlohmann::json::object();
}

std::string LoadBase(u64 title_id, const Common::UUID& user) {
    const auto state = LoadState();
    const auto it = state.find(StateKey(title_id, user));
    return it != state.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

void StoreBase(u64 title_id, const Common::UUID& user, const std::string& hash) {
    auto state = LoadState();
    state[StateKey(title_id, user)] = hash;
    const auto path = StatePath();
    auto temp = path;
    temp += ".tmp";
    if (!WriteWholeFile(temp, state.dump(2))) {
        LOG_ERROR(Frontend, "Save sync could not record its state");
        return;
    }
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) {
        LOG_ERROR(Frontend, "Save sync could not record its state: {}", ec.message());
    }
}

// --- Backups of the side that loses a conflict, or is replaced by a download. ---

/// Keeps a copy of a save about to be replaced. False when it could not: the caller must then
/// leave the save alone, since nothing else holds it.
[[nodiscard]] bool Backup(u64 title_id, std::string_view reason, std::string_view blob) {
    if (blob.empty()) {
        return true;
    }
    const auto dir = FS::GetEdenPath(FS::EdenPath::EdenDir) / "save_sync_backups" /
                     TitleName(title_id);
    const auto now_point = std::chrono::system_clock::now();
    const auto now = std::chrono::system_clock::to_time_t(now_point);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now_point.time_since_epoch())
                            .count() %
                        1000;
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    const auto name = fmt::format("{:04}{:02}{:02}-{:02}{:02}{:02}{:03}-{}.lsave",
                                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                                  local.tm_hour, local.tm_min, local.tm_sec, millis, reason);
    if (!WriteWholeFile(dir / name, blob)) {
        LOG_ERROR(Frontend, "Save sync could not back up the save of {}", TitleName(title_id));
        std::error_code ec;
        fs::remove(dir / name, ec);
        return false;
    }
    LOG_INFO(Frontend, "Save sync backed up {} to {}", TitleName(title_id),
             FS::PathToUTF8String(dir / name));

    // Names start with the time, so sorting puts the oldest first.
    std::vector<fs::path> backups;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator{dir, ec}) {
        if (entry.path().extension() == ".lsave") {
            backups.push_back(entry.path());
        }
    }
    std::ranges::sort(backups);
    while (backups.size() > BackupsKept) {
        fs::remove(backups.front(), ec);
        backups.erase(backups.begin());
    }
    return true;
}

void AppendU32(std::string& out, u32 value) {
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

void AppendU64(std::string& out, u64 value) {
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

template <typename T>
bool ReadValue(std::string_view& in, T& value) {
    if (in.size() < sizeof(T)) {
        return false;
    }
    std::memcpy(&value, in.data(), sizeof(T));
    in.remove_prefix(sizeof(T));
    return true;
}

Result Fail(std::string message) {
    return {Outcome::Failed, std::move(message)};
}

} // namespace

std::vector<u64> LocalTitles(const Common::UUID& user) {
    const auto user_save = FS::GetEdenPath(FS::EdenPath::SaveDir) / "user" / "save";
    const auto id = user.AsU128();
    std::vector<u64> titles;
    // The layout GetFullPath uses today, and the newer one it prefers when present.
    AddTitleFolders(titles, user_save / "0000000000000000" / fmt::format("{:016X}{:016X}", id[1], id[0]));
    AddTitleFolders(titles, user_save / "0000000000000000" / std::string(32, '0'));
    AddTitleFolders(titles, user_save / "account" / user.RawString());
    AddTitleFolders(titles, user_save / "device");
    std::ranges::sort(titles);
    const auto [first, last] = std::ranges::unique(titles);
    titles.erase(first, last);
    return titles;
}

void SetRunningTitle(u64 title_id) {
    running_title = title_id;
}

std::optional<Status> LastStatus() {
    std::scoped_lock lock{status_mutex};
    return last_status;
}

std::string DescribeSummary(const Summary& summary) {
    if (summary.store_failed) {
        return "Sync failed: " + summary.first_error;
    }
    std::vector<std::string> parts;
    if (summary.uploaded > 0) {
        parts.push_back(fmt::format("{} uploaded", summary.uploaded));
    }
    if (summary.downloaded > 0) {
        parts.push_back(fmt::format("{} downloaded", summary.downloaded));
    }
    if (summary.up_to_date > 0) {
        parts.push_back(fmt::format("{} up to date", summary.up_to_date));
    }
    if (summary.skipped > 0) {
        parts.push_back(fmt::format("{} waiting for the sync app", summary.skipped));
    }
    if (summary.needs_choice > 0) {
        parts.push_back(fmt::format("{} from another device (start the game to choose)",
                                    summary.needs_choice));
    }
    if (summary.upload_pending > 0) {
        parts.push_back(fmt::format("{} changed here and not uploaded (Sync now uploads them)",
                                    summary.upload_pending));
    }
    if (summary.conflicts > 0) {
        parts.push_back(fmt::format("{} changed on both devices (the other save backed up)",
                                    summary.conflicts));
    }
    if (summary.failed > 0) {
        parts.push_back(fmt::format("{} failed: {}", summary.failed, summary.first_error));
    }
    std::string text;
    if (parts.empty()) {
        text = "No saves to sync yet.";
    } else {
        text = "Saves: " + parts.front();
        for (std::size_t i = 1; i < parts.size(); ++i) {
            text += ", " + parts[i];
        }
        text += ".";
    }
    if (!summary.where.empty()) {
        text += fmt::format(" {} holds {} {}.", summary.where, summary.in_store,
                            summary.in_store == 1 ? "save" : "saves");
    }
    return text;
}

Summary SyncAll(Store& store, const Common::UUID& user, std::stop_token stop, bool may_upload) {
    Summary summary;
    std::vector<u64> remote;
    const auto listed = store.List(remote);
    summary.where = store.Where();
    summary.in_store = static_cast<int>(remote.size());
    if (!listed.ok) {
        summary.store_failed = true;
        summary.where.clear();
        summary.first_error = listed.error;
        LOG_WARNING(Frontend, "Save sync of every game failed: {}", listed.error);
        RecordStatus(DescribeSummary(summary), true);
        return summary;
    }
    auto titles = LocalTitles(user);
    titles.insert(titles.end(), remote.begin(), remote.end());
    std::ranges::sort(titles);
    const auto [first, last] = std::ranges::unique(titles);
    titles.erase(first, last);

    LOG_INFO(Frontend, "Save sync: checking {} games", titles.size());
    for (const u64 title_id : titles) {
        if (stop.stop_requested()) {
            break;
        }
        if (title_id == running_title.load()) {
            continue;
        }
        const auto result = SyncTitle(store, title_id, user, std::nullopt, may_upload);
        summary.conflicts += result.conflict && result.outcome != Outcome::NeedsChoice ? 1 : 0;
        switch (result.outcome) {
        case Outcome::Uploaded:
            ++summary.uploaded;
            break;
        case Outcome::Downloaded:
            ++summary.downloaded;
            break;
        case Outcome::UpToDate:
            ++summary.up_to_date;
            break;
        case Outcome::Skipped:
            ++summary.skipped;
            break;
        case Outcome::Failed:
            ++summary.failed;
            if (summary.first_error.empty()) {
                summary.first_error = result.message;
            }
            LOG_WARNING(Frontend, "Save sync of {:016X} failed: {}", title_id, result.message);
            break;
        case Outcome::NeedsChoice:
            ++summary.needs_choice;
            break;
        case Outcome::UploadPending:
            ++summary.upload_pending;
            break;
        case Outcome::NoSave:
            break;
        }
    }
    RecordStatus(DescribeSummary(summary), summary.failed > 0);
    return summary;
}

Result SyncTitleLocked(Store& store, u64 title_id, const Common::UUID& user,
                       std::optional<Choice> choice, bool may_upload);

std::string HashSnapshot(const Snapshot& snapshot) {
    if (snapshot.Empty()) {
        return {};
    }
    // Each file's name and content hash, in name order, then one hash over that list.
    std::string digest_input;
    for (const auto& [name, contents] : snapshot.files) {
        const auto file_hash = Common::CityHash128(contents.data(), contents.size());
        digest_input += fmt::format("{}\n{}\n{:016x}{:016x}\n", name, contents.size(),
                                    file_hash[1], file_hash[0]);
    }
    const auto hash = Common::CityHash128(digest_input.data(), digest_input.size());
    return fmt::format("{:016x}{:016x}", hash[1], hash[0]);
}

std::string PackSnapshot(const Snapshot& snapshot) {
    std::string out{Magic};
    AppendU64(out, static_cast<u64>(snapshot.modified_ms));
    AppendU32(out, static_cast<u32>(snapshot.files.size()));
    for (const auto& [name, contents] : snapshot.files) {
        AppendU32(out, static_cast<u32>(name.size()));
        out += name;
        AppendU64(out, contents.size());
        out += contents;
    }
    return out;
}

std::optional<Snapshot> UnpackSnapshot(std::string_view in) {
    if (!in.starts_with(Magic)) {
        return std::nullopt;
    }
    in.remove_prefix(Magic.size());
    Snapshot snapshot;
    u64 modified{};
    u32 count{};
    // Every file takes at least 12 bytes of sizes: a count the data can't hold is damage.
    if (!ReadValue(in, modified) || !ReadValue(in, count) || count > MaxSnapshotFiles ||
        count > in.size() / 12) {
        return std::nullopt;
    }
    snapshot.modified_ms = modified <= MaxModifiedMs ? static_cast<s64>(modified) : 0;
    for (u32 i = 0; i < count; ++i) {
        u32 name_size{};
        if (!ReadValue(in, name_size) || in.size() < name_size) {
            return std::nullopt;
        }
        std::string name{in.substr(0, name_size)};
        in.remove_prefix(name_size);
        u64 size{};
        if (!ReadValue(in, size) || in.size() < size) {
            return std::nullopt;
        }
        const bool account = name.starts_with(AccountPrefix);
        const bool device = name.starts_with(DevicePrefix);
        const auto relative = std::string_view{name}.substr(
            account ? AccountPrefix.size() : device ? DevicePrefix.size() : 0);
        if ((!account && !device) || !IsSafeRelativePath(relative)) {
            LOG_ERROR(Frontend, "Save sync refused a save with an unsafe path");
            return std::nullopt;
        }
        snapshot.files.emplace(std::move(name), std::string{in.substr(0, size)});
        in.remove_prefix(size);
    }
    if (!in.empty()) {
        return std::nullopt;
    }
    return snapshot;
}

std::string DeviceName() {
#ifdef _WIN32
    if (const char* name = std::getenv("COMPUTERNAME"); name != nullptr && *name != '\0') {
        return name;
    }
#else
    std::array<char, 256> name{};
    if (gethostname(name.data(), name.size() - 1) == 0 && name[0] != '\0') {
        return name.data();
    }
#endif
    return "Unknown device";
}

Result SyncTitleLocked(Store& store, u64 title_id, const Common::UUID& user,
                       std::optional<Choice> choice, bool may_upload) {
    std::scoped_lock lock{sync_mutex};
    const auto title = TitleName(title_id);

    const auto dirs = FindLocalDirs(title_id, user);
    if (!dirs) {
        return Fail("Could not open the save data folder.");
    }
    const auto local = ReadLocal(*dirs);
    if (!local) {
        return Fail("Could not read this game's save.");
    }
    const auto local_hash = HashSnapshot(*local);
    const auto base = LoadBase(title_id, user);

    std::optional<RemoteMeta> remote;
    if (auto got = store.GetMeta(title_id, remote); !got.ok) {
        return Fail(got.error);
    }

    // Sending this device's save when only it changed waits for the player's OK when asked to.
    const auto upload_if_allowed = [&](std::string message) -> std::optional<Result> {
        if (may_upload) {
            return std::nullopt;
        }
        Result result{Outcome::UploadPending, std::move(message)};
        result.offer = Offer{
            .device = remote ? remote->device : std::string{},
            .remote_modified_ms = remote ? remote->modified_ms : 0,
            .local_modified_ms = local->modified_ms,
        };
        return result;
    };

    const auto upload = [&](std::string message, bool conflict) -> Result {
        const RemoteMeta meta{
            .hash = local_hash,
            .modified_ms = local->modified_ms != 0 ? local->modified_ms : NowMs(),
            .device = DeviceName(),
        };
        if (auto sent = store.Upload(title_id, meta, PackSnapshot(*local)); !sent.ok) {
            return Fail(sent.error);
        }
        StoreBase(title_id, user, local_hash);
        LOG_INFO(Frontend, "Save sync: uploaded {} ({})", title, message);
        return {Outcome::Uploaded, std::move(message), conflict};
    };

    const auto download = [&](std::string message, bool conflict) -> Result {
        std::string blob;
        if (auto got = store.Download(title_id, blob); !got.ok) {
            return Fail(got.error);
        }
        const auto snapshot = UnpackSnapshot(blob);
        if (!snapshot) {
            return Fail("The synced save is damaged; this device's save was kept.");
        }
        if (HashSnapshot(*snapshot) != remote->hash) {
            // The blob doesn't match its information yet: a sync app is still copying it.
            LOG_WARNING(Frontend, "Save sync: the synced save of {} is still arriving", title);
            return {Outcome::Skipped,
                    "The synced save is still being copied; this device's save was kept."};
        }
        if (!local->Empty() &&
            !Backup(title_id, conflict ? "local-conflict" : "local", PackSnapshot(*local))) {
            return Fail("Could not back up this device's save, so it was kept. Check that the "
                        "disk has free space.");
        }
        if (!ApplyLocal(*dirs, *snapshot)) {
            return Fail("Could not write the synced save; this device's save was kept.");
        }
        // A part only this device had stays, so the save may now differ from the store's:
        // send the combined save so both sides match again.
        const auto merged = ReadLocal(*dirs);
        const auto merged_hash = merged ? HashSnapshot(*merged) : std::string{};
        if (merged && merged_hash != remote->hash) {
            const RemoteMeta meta{
                .hash = merged_hash,
                .modified_ms = std::max(merged->modified_ms, remote->modified_ms),
                .device = DeviceName(),
            };
            if (auto sent = store.Upload(title_id, meta, PackSnapshot(*merged)); !sent.ok) {
                LOG_WARNING(Frontend, "Save sync: could not upload the combined save of {}: {}",
                            title, sent.error);
            }
        }
        StoreBase(title_id, user, merged ? merged_hash : remote->hash);
        LOG_INFO(Frontend, "Save sync: downloaded {} from {} ({})", title, remote->device,
                 message);
        return {Outcome::Downloaded, std::move(message), conflict};
    };

    if (!remote && local->Empty()) {
        return {Outcome::NoSave, "No save to sync yet."};
    }
    if (!remote) {
        if (auto pending = upload_if_allowed("This device's save is not uploaded yet.")) {
            return *pending;
        }
        return upload("Save uploaded for the first time.", false);
    }
    if (remote->hash == local_hash) {
        if (base != local_hash) {
            StoreBase(title_id, user, local_hash);
        }
        return {Outcome::UpToDate, "Save is up to date."};
    }
    if (!local->Empty() && remote->hash == base) {
        if (auto pending = upload_if_allowed("This device's save changed and is not uploaded "
                                             "yet.")) {
            return *pending;
        }
        return upload("Save uploaded.", false);
    }

    // The store's save would replace this device's: only the player may decide that.
    const bool conflict = !local->Empty() && local_hash != base;
    if (!choice || *choice == Choice::Later) {
        Result result{Outcome::NeedsChoice,
                      fmt::format("A save from {} is waiting for your choice.", remote->device),
                      conflict};
        result.offer = Offer{
            .conflict = conflict,
            .local_empty = local->Empty(),
            .device = remote->device,
            .remote_modified_ms = remote->modified_ms,
            .local_modified_ms = local->modified_ms,
        };
        return result;
    }
    if (*choice == Choice::UseRemote) {
        return download(conflict ? fmt::format("Used the save from {}. This device's save was "
                                               "backed up.",
                                               remote->device)
                                 : fmt::format("Save synced from {}.", remote->device),
                        conflict);
    }
    if (local->Empty()) {
        return {Outcome::UpToDate, "This device has no save to keep."};
    }
    LOG_INFO(Frontend, "Save sync: keeping this device's save of {} over the one from {}", title,
             remote->device);
    std::string remote_blob;
    if (auto got = store.Download(title_id, remote_blob); got.ok) {
        if (!Backup(title_id, "remote-replaced", remote_blob)) {
            return Fail("Could not back up the other device's save before replacing it. Check "
                        "that the disk has free space.");
        }
    } else {
        return Fail("Could not back up the other device's save before replacing it: " +
                    got.error);
    }
    return upload(fmt::format("Kept this device's save and uploaded it. The save from {} was "
                              "backed up.",
                              remote->device),
                  conflict);
}

Result SyncTitle(Store& store, u64 title_id, const Common::UUID& user,
                 std::optional<Choice> choice, bool may_upload) {
    auto result = SyncTitleLocked(store, title_id, user, choice, may_upload);
    if (result.outcome != Outcome::NoSave && result.outcome != Outcome::NeedsChoice &&
        result.outcome != Outcome::UploadPending) {
        RecordStatus(fmt::format("{:016X}: {}", title_id, result.message),
                     result.outcome == Outcome::Failed);
    }
    return result;
}

} // namespace SaveSync
