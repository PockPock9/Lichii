// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace SaveSync {

/// What the store knows about one game's synced save, without its contents.
struct RemoteMeta {
    /// Content hash of the save, as written by SaveSync::HashSnapshot.
    std::string hash;
    /// Newest modification time of the save's files on the device that uploaded it, in
    /// milliseconds since the Unix epoch. Shown when the player chooses between two saves.
    s64 modified_ms{};
    /// Name of the device that uploaded it, for the log and the UI.
    std::string device;
};

/// The outcome of a store call. ok == false carries a message fit for the log and the UI.
struct StoreResult {
    bool ok{true};
    std::string error;

    static StoreResult Fail(std::string message) {
        return {false, std::move(message)};
    }
};

/// Where synced saves live. One blob per game, named by its program id. Calls block and may be
/// slow (network); run them off the UI thread.
class Store {
public:
    virtual ~Store() = default;

    /// Sets meta to nullopt when this game has no synced save yet.
    virtual StoreResult GetMeta(u64 title_id, std::optional<RemoteMeta>& meta) = 0;
    virtual StoreResult Download(u64 title_id, std::string& blob) = 0;
    virtual StoreResult Upload(u64 title_id, const RemoteMeta& meta, const std::string& blob) = 0;
    /// Every game that has a synced save.
    virtual StoreResult List(std::vector<u64>& title_ids) = 0;
    /// Where the saves are, for the UI: the folder, or the Google account.
    virtual std::string Where() const = 0;
};

/// Stores saves as files in a folder that a sync app keeps the same across devices.
class FolderStore final : public Store {
public:
    explicit FolderStore(std::filesystem::path root);

    StoreResult GetMeta(u64 title_id, std::optional<RemoteMeta>& meta) override;
    StoreResult Download(u64 title_id, std::string& blob) override;
    StoreResult Upload(u64 title_id, const RemoteMeta& meta, const std::string& blob) override;
    StoreResult List(std::vector<u64>& title_ids) override;
    std::string Where() const override;

private:
    std::filesystem::path root;
};

/// Stores saves in the Google Drive app data folder of the signed-in account: a hidden folder
/// only this OAuth client can see, so the drive.appdata scope grants no access to other files.
class GoogleDriveStore final : public Store {
public:
    GoogleDriveStore(std::string client_id, std::string client_secret);

    StoreResult GetMeta(u64 title_id, std::optional<RemoteMeta>& meta) override;
    StoreResult Download(u64 title_id, std::string& blob) override;
    StoreResult Upload(u64 title_id, const RemoteMeta& meta, const std::string& blob) override;
    StoreResult List(std::vector<u64>& title_ids) override;
    std::string Where() const override;

private:
    StoreResult EnsureAccessToken();
    /// A copy of the access token, taken under its lock: a refresh may replace it at any time.
    std::string CurrentToken();
    StoreResult FindFile(u64 title_id, std::optional<std::string>& file_id,
                         std::optional<RemoteMeta>* meta);

    std::string client_id;
    std::string client_secret;
    std::mutex token_mutex;
    std::string access_token;
    s64 access_expires_ms{};
};

namespace GoogleDrive {

/// True when this build carries its own Google OAuth client, so players only sign in.
bool HasBuiltInClient();
std::string BuiltInClientId();
std::string BuiltInClientSecret();

/// The client to use: the one entered in Settings when both fields are set, else the built-in.
std::string ClientId();
std::string ClientSecret();

/// True when a refresh token from an earlier sign-in is stored on this device.
bool IsSignedIn();

/// The signed-in Google account's email, empty until Lichii has looked it up. Two devices sync
/// only when both are signed in to the same account.
std::string AccountEmail();

/// Signs in through the browser (loopback redirect with PKCE) and stores the refresh token.
/// open_url opens the consent page; stop cancels the wait for the browser's answer.
StoreResult SignIn(const std::string& client_id, const std::string& client_secret,
                   const std::function<void(const std::string&)>& open_url,
                   std::stop_token stop);

/// Revokes the stored refresh token with Google (best effort) and forgets it.
void SignOut();

} // namespace GoogleDrive

/// Stores saves on a WebDAV server: Nextcloud, ownCloud, a Synology or QNAP NAS, Koofr, Box...
/// Layout as the folder store: <address>/Lichii Save Sync/<TITLE>.lsave and <TITLE>.json.
class WebDavStore final : public Store {
public:
    /// origin is "https://host:port"; path is the folder at that address, '/'-terminated and
    /// percent-encoded, as WebDav::ParseAddress returns them.
    WebDavStore(std::string origin, std::string path, std::string user, std::string password);

    StoreResult GetMeta(u64 title_id, std::optional<RemoteMeta>& meta) override;
    StoreResult Download(u64 title_id, std::string& blob) override;
    StoreResult Upload(u64 title_id, const RemoteMeta& meta, const std::string& blob) override;
    StoreResult List(std::vector<u64>& title_ids) override;
    std::string Where() const override;

private:
    StoreResult EnsureFolder();
    std::string FilePath(u64 title_id, std::string_view suffix) const;

    std::string origin;
    std::string folder;
    std::string user;
    std::string password;
    std::atomic_bool folder_ready{false};
};

namespace WebDav {

struct Address {
    /// "https://host:port", for the HTTP client.
    std::string origin;
    /// The folder at the address, starting and ending with '/', percent-encoded.
    std::string path;
    /// The host alone, for the UI.
    std::string host;
};

/// Splits and checks a server address. Plain http is refused unless the server is on this
/// network (a private or loopback address, or a .local name), since it would send the password
/// readable to anyone in between. Sets error and returns nullopt when the address can't be used.
std::optional<Address> ParseAddress(std::string_view url, std::string& error);

/// True when a WebDAV password for this server and user name is stored on this device.
bool HasPassword(const std::string& url, const std::string& user);
/// Stores the password readable by this user only; on Windows it is also encrypted. It is tied
/// to the server and user name: after either changes it is not sent until entered again.
StoreResult SavePassword(const std::string& url, const std::string& user,
                         const std::string& password);
void ForgetPassword();

/// Signs in with the stored password and reads the folder at the address, changing nothing on
/// the server.
StoreResult TestConnection(const std::string& url, const std::string& user);

} // namespace WebDav

/// The store the settings ask for, or nullptr with error set when sync can't run.
std::unique_ptr<Store> MakeConfiguredStore(std::string& error);

} // namespace SaveSync
