// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <thread>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/httplib.h"
#include "common/logging.h"
#include "common/nextendo.h"
#include "common/net/ca_store.h"
#include "common/settings.h"
#include "frontend_common/save_sync_store.h"
#include "save_sync_client.h"

#ifdef _WIN32
#include <windows.h>
#include <dpapi.h>
#endif

namespace SaveSync {

namespace {

namespace FS = Common::FS;

/// No save comes near this; it bounds what a damaged or hostile store can make Lichii load.
constexpr std::size_t MaxSaveBytes = std::size_t{1} << 30;

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string TitleName(u64 title_id) {
    return fmt::format("{:016X}", title_id);
}

/// The program id in a "<16 hex digits><suffix>" name, or nullopt for any other name.
std::optional<u64> TitleFromName(std::string_view name, std::string_view suffix) {
    if (name.size() != 16 + suffix.size() || !name.ends_with(suffix)) {
        return std::nullopt;
    }
    u64 value{};
    for (const char c : name.substr(0, 16)) {
        const int digit = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                          : (c >= 'A' && c <= 'F')                    ? c - 'A' + 10
                          : (c >= 'a' && c <= 'f')                    ? c - 'a' + 10
                                                                      : -1;
        if (digit < 0) {
            return std::nullopt;
        }
        value = (value << 4) | static_cast<u64>(digit);
    }
    return value;
}

bool ReadWholeFile(const std::filesystem::path& path, std::string& out) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    return !file.bad();
}

/// Writes beside the target and renames over it, so a reader (or a sync app) never sees half a
/// file.
/// owner_only makes the file readable by its owner alone from before any data is in it.
bool WriteFileAtomic(const std::filesystem::path& path, std::string_view data,
                     bool owner_only = false) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    auto temp = path;
    temp += ".tmp";
    if (owner_only) {
        std::filesystem::remove(temp, ec);
        std::ofstream{temp, std::ios::binary | std::ios::trunc};
        std::filesystem::permissions(temp,
                                     std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace, ec);
    }
    {
        std::ofstream file{temp, std::ios::binary | std::ios::trunc};
        if (!file) {
            return false;
        }
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!file) {
            return false;
        }
    }
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    return true;
}

/// Text another device or a server wrote, that the UI shows (device names, error codes): keep it
/// short, one line, and free of markup characters.
std::string CleanRemoteText(std::string_view name) {
    std::string out;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f || c == '<' || c == '>' || c == '&' || c == '"') {
            continue;
        }
        out += c;
        if (out.size() >= 64) {
            break;
        }
    }
    // Don't end inside a UTF-8 sequence cut at the limit.
    while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) {
        out.pop_back();
    }
    if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0) {
        out.pop_back();
    }
    return out.empty() ? std::string{"another device"} : out;
}

nlohmann::json MetaToJson(const RemoteMeta& meta) {
    return {{"hash", meta.hash},
            {"modified_ms", std::to_string(meta.modified_ms)},
            {"device", meta.device}};
}

std::optional<RemoteMeta> MetaFromJson(const nlohmann::json& json) {
    if (!json.is_object() || !json.contains("hash") || !json["hash"].is_string()) {
        return std::nullopt;
    }
    RemoteMeta meta;
    meta.hash = json["hash"].get<std::string>();
    try {
        if (const auto it = json.find("modified_ms"); it != json.end()) {
            meta.modified_ms = it->is_string() ? std::stoll(it->get<std::string>())
                                               : it->get<s64>();
        }
    } catch (...) {
        meta.modified_ms = 0;
    }
    // Shown to the player as a date: drop times no clock can show (before 1970, after 2255).
    if (meta.modified_ms < 0 || meta.modified_ms > (s64{1} << 43)) {
        meta.modified_ms = 0;
    }
    if (const auto it = json.find("device"); it != json.end() && it->is_string()) {
        meta.device = CleanRemoteText(it->get<std::string>());
    }
    return meta;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Folder store
//
// Layout: <root>/Lichii Save Sync/<TITLE>.lsave and <TITLE>.json. The JSON is written after the
// blob, and Download checks the blob against it, so a blob a sync app has not finished copying
// is never taken.

FolderStore::FolderStore(std::filesystem::path root_)
    : root{std::move(root_) / "Lichii Save Sync"} {}

StoreResult FolderStore::GetMeta(u64 title_id, std::optional<RemoteMeta>& meta) {
    meta.reset();
    std::error_code ec;
    if (!std::filesystem::is_directory(root.parent_path(), ec)) {
        return StoreResult::Fail(
            fmt::format("The save sync folder {} is not available.",
                        FS::PathToUTF8String(root.parent_path())));
    }
    const auto meta_path = root / (TitleName(title_id) + ".json");
    if (!std::filesystem::exists(meta_path, ec)) {
        return {};
    }
    std::string text;
    if (!ReadWholeFile(meta_path, text)) {
        return StoreResult::Fail("Could not read the synced save information.");
    }
    const auto json = nlohmann::json::parse(text, nullptr, false);
    meta = MetaFromJson(json);
    if (!meta) {
        return StoreResult::Fail("The synced save information is damaged.");
    }
    return {};
}

StoreResult FolderStore::Download(u64 title_id, std::string& blob) {
    const auto path = root / (TitleName(title_id) + ".lsave");
    std::error_code ec;
    if (const auto size = std::filesystem::file_size(path, ec); !ec && size > MaxSaveBytes) {
        return StoreResult::Fail("The synced save is larger than Lichii accepts (1 GiB).");
    }
    if (!ReadWholeFile(path, blob)) {
        return StoreResult::Fail("Could not read the synced save.");
    }
    return {};
}

StoreResult FolderStore::Upload(u64 title_id, const RemoteMeta& meta, const std::string& blob) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root.parent_path(), ec)) {
        return StoreResult::Fail(
            fmt::format("The save sync folder {} is not available.",
                        FS::PathToUTF8String(root.parent_path())));
    }
    if (!WriteFileAtomic(root / (TitleName(title_id) + ".lsave"), blob)) {
        return StoreResult::Fail("Could not write the save to the sync folder.");
    }
    if (!WriteFileAtomic(root / (TitleName(title_id) + ".json"), MetaToJson(meta).dump(2))) {
        return StoreResult::Fail("Could not write the save information to the sync folder.");
    }
    return {};
}

StoreResult FolderStore::List(std::vector<u64>& title_ids) {
    title_ids.clear();
    std::error_code ec;
    if (!std::filesystem::is_directory(root.parent_path(), ec)) {
        return StoreResult::Fail(
            fmt::format("The save sync folder {} is not available.",
                        FS::PathToUTF8String(root.parent_path())));
    }
    for (const auto& entry : std::filesystem::directory_iterator{root, ec}) {
        if (const auto title =
                TitleFromName(FS::PathToUTF8String(entry.path().filename()), ".json")) {
            title_ids.push_back(*title);
        }
    }
    return {};
}

std::string FolderStore::Where() const {
    return FS::PathToUTF8String(root);
}

// ---------------------------------------------------------------------------------------------
// Google Drive store

namespace {

constexpr std::string_view ApiHost = "https://www.googleapis.com";
constexpr std::string_view OAuthHost = "https://oauth2.googleapis.com";
constexpr std::string_view AuthorizeUrl = "https://accounts.google.com/o/oauth2/v2/auth";
constexpr std::string_view DriveScope = "https://www.googleapis.com/auth/drive.appdata";
constexpr int TimeoutSeconds = 30;
// A server that is off (a NAS asleep, no network) must not hold a game's start for long.
constexpr int ConnectTimeoutSeconds = 10;
// Large saves upload in one request; give it room on slow links.
constexpr int TransferTimeoutSeconds = 300;

std::filesystem::path TokenPath() {
    return FS::GetEdenPath(FS::EdenPath::ConfigDir) / "save_sync_google.json";
}

std::mutex token_file_mutex;

#ifdef _WIN32
/// Encrypts with the Windows account's key (DPAPI): only this user on this computer can read it.
std::optional<std::string> ProtectSecret(std::string_view plain) {
    DATA_BLOB in{static_cast<DWORD>(plain.size()),
                 reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"Lichii save sync", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::nullopt;
    }
    std::string sealed = Common::HexToString(std::span<const u8>{out.pbData, out.cbData});
    LocalFree(out.pbData);
    return sealed;
}

std::optional<std::string> UnprotectSecret(std::string_view sealed_hex) {
    auto sealed = Common::HexStringToVector(sealed_hex, false);
    DATA_BLOB in{static_cast<DWORD>(sealed.size()), sealed.data()};
    DATA_BLOB out{};
    if (sealed.empty() || !CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr,
                                              CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::nullopt;
    }
    std::string plain{reinterpret_cast<const char*>(out.pbData), out.cbData};
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plain;
}
#endif

nlohmann::json LoadTokenJsonLocked() {
    std::string text;
    if (!ReadWholeFile(TokenPath(), text)) {
        return nlohmann::json::object();
    }
    auto json = nlohmann::json::parse(text, nullptr, false);
    return json.is_object() ? json : nlohmann::json::object();
}

/// Writes the token file readable by its owner only; on Windows the token is also encrypted.
bool StoreTokenLocked(const std::string& refresh_token, const std::string& email) {
    nlohmann::json json = nlohmann::json::object();
#ifdef _WIN32
    const auto sealed = ProtectSecret(refresh_token);
    if (!sealed) {
        LOG_ERROR(Frontend, "Save sync could not encrypt the Google sign-in");
        return false;
    }
    json["protected_refresh_token"] = *sealed;
#else
    json["refresh_token"] = refresh_token;
#endif
    if (!email.empty()) {
        json["email"] = email;
    }
    return WriteFileAtomic(TokenPath(), json.dump(), true);
}

/// A string field of the token file, empty when missing.
std::string LoadTokenField(const char* field) {
    std::scoped_lock lock{token_file_mutex};
    const auto json = LoadTokenJsonLocked();
    const auto it = json.find(field);
    return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::string LoadRefreshToken() {
    std::scoped_lock lock{token_file_mutex};
    const auto json = LoadTokenJsonLocked();
    const auto field = [&json](const char* name) {
        const auto it = json.find(name);
        return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
#ifdef _WIN32
    if (const auto sealed = field("protected_refresh_token"); !sealed.empty()) {
        // Another Windows account, or a copy from another computer, can't decrypt it.
        return UnprotectSecret(sealed).value_or(std::string{});
    }
    // A sign-in stored before encryption: encrypt it now.
    const auto plain = field("refresh_token");
    if (!plain.empty()) {
        StoreTokenLocked(plain, field("email"));
    }
    return plain;
#else
    return field("refresh_token");
#endif
}

bool StoreRefreshToken(const std::string& refresh_token, const std::string& email) {
    std::scoped_lock lock{token_file_mutex};
    return StoreTokenLocked(refresh_token, email);
}

void ForgetRefreshToken() {
    std::scoped_lock lock{token_file_mutex};
    std::error_code ec;
    std::filesystem::remove(TokenPath(), ec);
}

httplib::Client MakeClient(std::string_view host, int timeout_seconds) {
    httplib::Client client{std::string{host}};
    client.set_connection_timeout(ConnectTimeoutSeconds);
    client.set_read_timeout(timeout_seconds);
    client.set_write_timeout(timeout_seconds);
    Common::Net::ConfigureCaStore(client);
    return client;
}

std::string PercentEncode(std::string_view text) {
    std::string out;
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '.' || c == '_' || c == '~') {
            out += c;
        } else {
            out += fmt::format("%{:02X}", u);
        }
    }
    return out;
}

std::optional<std::string> RandomState() {
    // A PKCE verifier is 32 random bytes from OpenSSL, base64url encoded: a fine state value.
    auto random = Common::Nextendo::MakePkce();
    if (!random) {
        return std::nullopt;
    }
    return std::move(random->verifier);
}

/// A short reason from a failed Google response, without echoing tokens.
std::string DescribeFailure(const httplib::Result& result, std::string_view action) {
    if (!result) {
        return fmt::format("Could not reach Google to {} ({}).", action,
                           httplib::to_string(result.error()));
    }
    std::string detail;
    const auto json = nlohmann::json::parse(result->body, nullptr, false);
    if (json.is_object()) {
        if (const auto it = json.find("error_description"); it != json.end() && it->is_string()) {
            detail = it->get<std::string>();
        } else if (const auto err = json.find("error"); err != json.end()) {
            if (err->is_string()) {
                detail = err->get<std::string>();
            } else if (err->is_object() && err->contains("message") &&
                       (*err)["message"].is_string()) {
                detail = (*err)["message"].get<std::string>();
            }
        }
    }
    if (detail.empty()) {
        return fmt::format("Google refused to {} (HTTP {}).", action, result->status);
    }
    return fmt::format("Google refused to {} (HTTP {}): {}", action, result->status, detail);
}

/// The account's email from Drive (drive.appdata may read it), or empty when Google won't say.
std::string FetchAccountEmail(const std::string& access_token) {
    auto client = MakeClient(ApiHost, TimeoutSeconds);
    const auto result = client.Get("/drive/v3/about?fields=user(emailAddress)",
                                   httplib::Headers{{"Authorization", "Bearer " + access_token}});
    if (!result || result->status != 200) {
        LOG_WARNING(Frontend, "Save sync could not look up the Google account: {}",
                    DescribeFailure(result, "name the account"));
        return {};
    }
    const auto json = nlohmann::json::parse(result->body, nullptr, false);
    if (!json.is_object() || !json.contains("user") || !json["user"].is_object()) {
        return {};
    }
    return json["user"].value("emailAddress", std::string{});
}

/// The sign-in page loads nothing and must not leak its URL (which held the code) or be cached.
void SetPageHeaders(httplib::Response& response) {
    response.set_header("Cache-Control", "no-store");
    response.set_header("Referrer-Policy", "no-referrer");
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_header("Content-Security-Policy",
                        "default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'");
}

/// The page the browser shows when Google sends it back to Lichii.
std::string SignInPage(bool signed_in) {
    constexpr std::string_view page = R"(<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>Lichii</title>
<style>
:root{--bg:#0b0c10;--card:#15161e;--text:#fff;--soft:#b8b9c2;--line:rgba(255,255,255,.08);
--tone:#7ee2a8;--accent:#ff6b95}
@media (prefers-color-scheme:light){:root{--bg:#f6f4f8;--card:#fdfbfe;--text:#211d29;
--soft:#5d5668;--line:rgba(33,29,41,.12);--tone:#176c46;--accent:#a61e53}}
.problem{--tone:#ffd37a}
@media (prefers-color-scheme:light){.problem{--tone:#795307}}
*{box-sizing:border-box}
body{margin:0;min-height:100vh;display:grid;place-items:center;background:var(--bg);
color:var(--text);font:16px/1.5 "Segoe UI",system-ui,-apple-system,sans-serif}
.card{width:min(420px,calc(100vw - 32px));padding:36px 32px 30px;text-align:center;
background:var(--card);border:1px solid var(--line);border-radius:22px;
box-shadow:0 18px 50px rgba(0,0,0,.35);animation:rise .5s cubic-bezier(.2,.8,.2,1)}
.badge{width:84px;height:84px;margin:0 auto 18px}
.ring{fill:none;stroke:var(--tone);stroke-width:5;stroke-linecap:round;stroke-dasharray:240;
stroke-dashoffset:240;animation:draw .7s .15s ease-out forwards;transform:rotate(-90deg);
transform-origin:50% 50%}
.disc{fill:var(--tone);opacity:.14}
.mark{fill:none;stroke:var(--tone);stroke-width:6;stroke-linecap:round;stroke-linejoin:round;
stroke-dasharray:60;stroke-dashoffset:60;animation:draw .45s .7s ease-out forwards}
h1{margin:0 0 8px;font-size:22px;font-weight:600}
p{margin:0;color:var(--soft)}
.brand{margin-top:22px;font-size:13px;color:var(--accent);font-weight:600;letter-spacing:.04em}
@keyframes draw{to{stroke-dashoffset:0}}
@keyframes rise{from{opacity:0;transform:translateY(12px) scale(.98)}}
</style></head><body>
<main class="card{CLASS}">
<svg class="badge" viewBox="0 0 84 84" aria-hidden="true">
<circle class="disc" cx="42" cy="42" r="36"/><circle class="ring" cx="42" cy="42" r="38"/>
{MARK}</svg>
<h1>{TITLE}</h1><p>{TEXT}</p><div class="brand">LICHII SAVE SYNC</div>
</main></body></html>)";
    std::string html{page};
    const auto replace = [&html](std::string_view key, std::string_view value) {
        html.replace(html.find(key), key.size(), value);
    };
    replace("{CLASS}", signed_in ? "" : " problem");
    replace("{MARK}", signed_in ? R"(<path class="mark" d="M27 43l10 10 20-22"/>)"
                                : R"(<path class="mark" d="M42 26v20M42 57v1"/>)");
    replace("{TITLE}", signed_in ? "You're signed in" : "Sign-in not completed");
    replace("{TEXT}", signed_in ? "Lichii can now keep your saves in Google Drive. You can close "
                                  "this tab and go back to Lichii."
                                : "Google Drive wasn't connected. You can close this tab and "
                                  "try again from Lichii's settings.");
    return html;
}

bool IsInvalidGrant(const httplib::Result& result) {
    if (!result || result->status != 400) {
        return false;
    }
    const auto json = nlohmann::json::parse(result->body, nullptr, false);
    return json.is_object() && json.value("error", std::string{}) == "invalid_grant";
}

} // namespace

GoogleDriveStore::GoogleDriveStore(std::string client_id_, std::string client_secret_)
    : client_id{std::move(client_id_)}, client_secret{std::move(client_secret_)} {}

StoreResult GoogleDriveStore::EnsureAccessToken() {
    std::scoped_lock lock{token_mutex};
    // Refresh a minute early so a request never starts with a token about to expire.
    if (!access_token.empty() && NowMs() < access_expires_ms - 60'000) {
        return {};
    }
    const auto refresh_token = LoadRefreshToken();
    if (refresh_token.empty()) {
        return StoreResult::Fail("Sign in to Google Drive in Settings > Filesystem > Save Sync.");
    }
    auto client = MakeClient(OAuthHost, TimeoutSeconds);
    const httplib::Params form{
        {"grant_type", "refresh_token"},
        {"refresh_token", refresh_token},
        {"client_id", client_id},
        {"client_secret", client_secret},
    };
    const auto result = client.Post("/token", form);
    if (IsInvalidGrant(result)) {
        // Revoked in the Google account, or expired: only a new sign-in helps.
        ForgetRefreshToken();
        return StoreResult::Fail(
            "The Google Drive sign-in has expired or was removed. Sign in again in Settings.");
    }
    if (!result || result->status != 200) {
        return StoreResult::Fail(DescribeFailure(result, "renew the Google Drive sign-in"));
    }
    const auto json = nlohmann::json::parse(result->body, nullptr, false);
    if (!json.is_object() || !json.contains("access_token") ||
        !json["access_token"].is_string()) {
        return StoreResult::Fail("Google sent an unexpected sign-in response.");
    }
    access_token = json["access_token"].get<std::string>();
    access_expires_ms = NowMs() + json.value("expires_in", s64{3600}) * 1000;
    return {};
}

std::string GoogleDriveStore::CurrentToken() {
    std::scoped_lock lock{token_mutex};
    return access_token;
}

StoreResult GoogleDriveStore::FindFile(u64 title_id, std::optional<std::string>& file_id,
                                       std::optional<RemoteMeta>* meta) {
    file_id.reset();
    if (meta) {
        meta->reset();
    }
    if (auto token = EnsureAccessToken(); !token.ok) {
        return token;
    }
    auto client = MakeClient(ApiHost, TimeoutSeconds);
    const auto query = fmt::format("name = '{}.lsave' and trashed = false", TitleName(title_id));
    const auto path = fmt::format("/drive/v3/files?spaces=appDataFolder&pageSize=10"
                                  "&orderBy=modifiedTime%20desc"
                                  "&fields=files(id%2CappProperties)&q={}",
                                  PercentEncode(query));
    const httplib::Headers headers{{"Authorization", "Bearer " + CurrentToken()}};
    const auto result = client.Get(path, headers);
    if (!result || result->status != 200) {
        return StoreResult::Fail(DescribeFailure(result, "list synced saves"));
    }
    const auto json = nlohmann::json::parse(result->body, nullptr, false);
    if (!json.is_object() || !json.contains("files") || !json["files"].is_array()) {
        return StoreResult::Fail("Google Drive sent an unexpected file list.");
    }
    // Two devices creating the same save at once can leave two files: the newest is the one
    // that counts, and the next upload replaces it.
    for (const auto& file : json["files"]) {
        if (!file.contains("id") || !file["id"].is_string()) {
            continue;
        }
        file_id = file["id"].get<std::string>();
        if (meta && file.contains("appProperties")) {
            *meta = MetaFromJson(file["appProperties"]);
        }
        break;
    }
    return {};
}

StoreResult GoogleDriveStore::GetMeta(u64 title_id, std::optional<RemoteMeta>& meta) {
    std::optional<std::string> file_id;
    auto result = FindFile(title_id, file_id, &meta);
    if (result.ok && file_id && !meta) {
        return StoreResult::Fail("The synced save on Google Drive has no save information.");
    }
    return result;
}

StoreResult GoogleDriveStore::Download(u64 title_id, std::string& blob) {
    std::optional<std::string> file_id;
    if (auto found = FindFile(title_id, file_id, nullptr); !found.ok) {
        return found;
    }
    if (!file_id) {
        return StoreResult::Fail("The synced save is no longer on Google Drive.");
    }
    auto client = MakeClient(ApiHost, TransferTimeoutSeconds);
    const httplib::Headers headers{{"Authorization", "Bearer " + CurrentToken()}};
    blob.clear();
    bool too_large = false;
    const auto result = client.Get(
        fmt::format("/drive/v3/files/{}?alt=media", PercentEncode(*file_id)), headers,
        [&](const char* data, std::size_t length) {
            if (blob.size() + length > MaxSaveBytes) {
                too_large = true;
                return false;
            }
            blob.append(data, length);
            return true;
        });
    if (too_large) {
        blob.clear();
        return StoreResult::Fail("The synced save is larger than Lichii accepts (1 GiB).");
    }
    if (!result || result->status != 200) {
        blob.clear();
        return StoreResult::Fail(DescribeFailure(result, "download the save"));
    }
    return {};
}

StoreResult GoogleDriveStore::Upload(u64 title_id, const RemoteMeta& meta,
                                     const std::string& blob) {
    std::optional<std::string> file_id;
    if (auto found = FindFile(title_id, file_id, nullptr); !found.ok) {
        return found;
    }
    auto client = MakeClient(ApiHost, TimeoutSeconds);
    const httplib::Headers headers{
        {"Authorization", "Bearer " + CurrentToken()},
        {"X-Upload-Content-Type", "application/octet-stream"},
        {"X-Upload-Content-Length", std::to_string(blob.size())},
    };

    // A resumable session takes saves of any size; a multipart upload stops at 5 MB.
    nlohmann::json metadata{{"appProperties", MetaToJson(meta)}};
    httplib::Result session;
    if (file_id) {
        session = client.Patch(fmt::format("/upload/drive/v3/files/{}?uploadType=resumable",
                                           PercentEncode(*file_id)),
                               headers, metadata.dump(), "application/json; charset=UTF-8");
    } else {
        metadata["name"] = TitleName(title_id) + ".lsave";
        metadata["parents"] = nlohmann::json::array({"appDataFolder"});
        session = client.Post("/upload/drive/v3/files?uploadType=resumable", headers,
                              metadata.dump(), "application/json; charset=UTF-8");
    }
    if (!session || session->status != 200) {
        return StoreResult::Fail(DescribeFailure(session, "start the save upload"));
    }
    const auto location = session->get_header_value("Location");
    if (!location.starts_with(fmt::format("{}/", ApiHost))) {
        return StoreResult::Fail("Google Drive sent an unexpected upload address.");
    }

    auto upload_client = MakeClient(ApiHost, TransferTimeoutSeconds);
    const auto result =
        upload_client.Put(location.substr(ApiHost.size()),
                          httplib::Headers{{"Authorization", "Bearer " + CurrentToken()}}, blob,
                          "application/octet-stream");
    if (!result || (result->status != 200 && result->status != 201)) {
        return StoreResult::Fail(DescribeFailure(result, "upload the save"));
    }
    return {};
}

StoreResult GoogleDriveStore::List(std::vector<u64>& title_ids) {
    title_ids.clear();
    if (auto token = EnsureAccessToken(); !token.ok) {
        return token;
    }
    auto client = MakeClient(ApiHost, TimeoutSeconds);
    const httplib::Headers headers{{"Authorization", "Bearer " + CurrentToken()}};
    std::string page_token;
    do {
        auto path = fmt::format("/drive/v3/files?spaces=appDataFolder&pageSize=1000"
                                "&fields=nextPageToken%2Cfiles(name)&q={}",
                                PercentEncode("trashed = false"));
        if (!page_token.empty()) {
            path += "&pageToken=" + PercentEncode(page_token);
        }
        const auto result = client.Get(path, headers);
        if (!result || result->status != 200) {
            return StoreResult::Fail(DescribeFailure(result, "list synced saves"));
        }
        const auto json = nlohmann::json::parse(result->body, nullptr, false);
        if (!json.is_object() || !json.contains("files") || !json["files"].is_array()) {
            return StoreResult::Fail("Google Drive sent an unexpected file list.");
        }
        for (const auto& file : json["files"]) {
            if (file.contains("name") && file["name"].is_string()) {
                if (const auto title = TitleFromName(file["name"].get<std::string>(), ".lsave")) {
                    title_ids.push_back(*title);
                }
            }
        }
        page_token = json.value("nextPageToken", std::string{});
    } while (!page_token.empty());

    // Sign-ins from before the account was recorded: look it up once, so Settings can show it.
    if (GoogleDrive::AccountEmail().empty()) {
        if (const auto email = FetchAccountEmail(CurrentToken()); !email.empty()) {
            const auto refresh_token = LoadRefreshToken();
            if (!refresh_token.empty()) {
                StoreRefreshToken(refresh_token, email);
            }
        }
    }
    return {};
}

std::string GoogleDriveStore::Where() const {
    const auto email = GoogleDrive::AccountEmail();
    return email.empty() ? std::string{"Google Drive"} : fmt::format("Google Drive ({})", email);
}

namespace GoogleDrive {

namespace {
bool HasCustomClient() {
    return !Settings::values.save_sync_google_client_id.GetValue().empty() &&
           !Settings::values.save_sync_google_client_secret.GetValue().empty();
}
} // namespace

bool HasBuiltInClient() {
    return *BuiltIn::GoogleClientId != '\0' && *BuiltIn::GoogleClientSecret != '\0';
}

std::string BuiltInClientId() {
    return BuiltIn::GoogleClientId;
}

std::string BuiltInClientSecret() {
    return BuiltIn::GoogleClientSecret;
}

std::string ClientId() {
    return HasCustomClient() ? Settings::values.save_sync_google_client_id.GetValue()
                             : std::string{BuiltIn::GoogleClientId};
}

std::string ClientSecret() {
    return HasCustomClient() ? Settings::values.save_sync_google_client_secret.GetValue()
                             : std::string{BuiltIn::GoogleClientSecret};
}

bool IsSignedIn() {
    return !LoadRefreshToken().empty();
}

std::string AccountEmail() {
    return LoadTokenField("email");
}

StoreResult SignIn(const std::string& client_id, const std::string& client_secret,
                   const std::function<void(const std::string&)>& open_url,
                   std::stop_token stop) {
    if (client_id.empty() || client_secret.empty()) {
        return StoreResult::Fail("This build has no Google client: enter the OAuth client ID "
                                 "and secret first.");
    }
    static std::atomic_bool running{false};
    if (running.exchange(true)) {
        return StoreResult::Fail("A Google Drive sign-in is already running.");
    }
    struct Running {
        ~Running() {
            running = false;
        }
    } running_guard;

    const auto pkce = Common::Nextendo::MakePkce();
    const auto state = RandomState();
    if (!pkce || !state) {
        return StoreResult::Fail("Lichii could not generate a random sign-in key.");
    }

    std::mutex mutex;
    std::condition_variable_any cv;
    std::optional<std::string> code;
    std::optional<std::string> denied;

    httplib::Server server;
    // Google redirects desktop clients to the loopback address on any port (RFC 8252).
    server.Get("/", [&](const httplib::Request& request, httplib::Response& response) {
        if (request.get_param_value("state") != *state) {
            response.status = 400;
            response.set_content("This sign-in reply is not for Lichii's current sign-in.",
                                 "text/plain; charset=utf-8");
            return;
        }
        std::scoped_lock lock{mutex};
        if (request.has_param("error")) {
            denied = request.get_param_value("error");
            SetPageHeaders(response);
            response.set_content(SignInPage(false), "text/html; charset=utf-8");
        } else {
            code = request.get_param_value("code");
            SetPageHeaders(response);
            response.set_content(SignInPage(true), "text/html; charset=utf-8");
        }
        cv.notify_all();
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        return StoreResult::Fail("Lichii could not listen for the sign-in reply on 127.0.0.1.");
    }
    std::thread listener{[&server] { void(server.listen_after_bind()); }};
    struct Listening {
        ~Listening() {
            server.stop();
            thread.join();
        }
        httplib::Server& server;
        std::thread& thread;
    } listening{server, listener};
    server.wait_until_ready();

    const auto redirect_uri = fmt::format("http://127.0.0.1:{}", port);
    open_url(fmt::format("{}?response_type=code&client_id={}&redirect_uri={}&scope={}"
                         "&state={}&code_challenge={}&code_challenge_method=S256"
                         "&access_type=offline&prompt=consent",
                         AuthorizeUrl, PercentEncode(client_id), PercentEncode(redirect_uri),
                         PercentEncode(DriveScope), PercentEncode(*state),
                         PercentEncode(pkce->challenge)));

    {
        std::unique_lock lock{mutex};
        cv.wait_for(lock, stop, std::chrono::minutes{5},
                    [&] { return code.has_value() || denied.has_value(); });
        if (denied) {
            return StoreResult::Fail(*denied == "access_denied"
                                         ? "Google Drive access was declined."
                                         : "Google sign-in failed: " + CleanRemoteText(*denied));
        }
        if (!code) {
            return StoreResult::Fail(stop.stop_requested() ? "Sign-in was cancelled."
                                                           : "Sign-in timed out.");
        }
    }

    auto client = MakeClient(OAuthHost, TimeoutSeconds);
    const httplib::Params form{
        {"grant_type", "authorization_code"}, {"code", *code},
        {"client_id", client_id},             {"client_secret", client_secret},
        {"redirect_uri", redirect_uri},       {"code_verifier", pkce->verifier},
    };
    const auto result = client.Post("/token", form);
    if (!result || result->status != 200) {
        return StoreResult::Fail(DescribeFailure(result, "finish the sign-in"));
    }
    const auto json = nlohmann::json::parse(result->body, nullptr, false);
    if (!json.is_object() || !json.contains("refresh_token") ||
        !json["refresh_token"].is_string()) {
        return StoreResult::Fail("Google did not grant offline access, so Lichii can't sync in "
                                 "the background. Try signing in again.");
    }
    const auto scope = json.value("scope", std::string{});
    if (scope.find(DriveScope) == std::string::npos) {
        return StoreResult::Fail("Google Drive access was not granted. Allow Lichii to see its "
                                 "own configuration data when Google asks.");
    }
    const auto email = FetchAccountEmail(json.value("access_token", std::string{}));
    if (!StoreRefreshToken(json["refresh_token"].get<std::string>(), email)) {
        return StoreResult::Fail("Lichii could not store the Google Drive sign-in.");
    }
    LOG_INFO(Frontend, "Signed in to Google Drive for save sync");
    return {};
}

void SignOut() {
    const auto refresh_token = LoadRefreshToken();
    ForgetRefreshToken();
    if (refresh_token.empty()) {
        return;
    }
    auto client = MakeClient(OAuthHost, TimeoutSeconds);
    const auto result = client.Post("/revoke", httplib::Params{{"token", refresh_token}});
    if (!result || result->status != 200) {
        LOG_WARNING(Frontend, "Google did not confirm the save sync sign-out: {}",
                    DescribeFailure(result, "revoke the sign-in"));
    }
}

} // namespace GoogleDrive

// ---------------------------------------------------------------------------------------------
// WebDAV store

namespace {

constexpr std::string_view WebDavFolder = "Lichii%20Save%20Sync/";
/// Save information and folder listings are small; this bounds what a server can make Lichii
/// hold in memory for them.
constexpr std::size_t MaxListingBytes = std::size_t{16} << 20;

std::filesystem::path WebDavSecretPath() {
    return FS::GetEdenPath(FS::EdenPath::ConfigDir) / "save_sync_webdav.json";
}

std::mutex webdav_secret_mutex;

/// Who a stored password is for: the server and the user name. The user name is not secret.
std::string WebDavAccount(std::string_view origin, std::string_view user) {
    std::string account{origin};
    for (auto& c : account) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return fmt::format("{}\n{}", account, user);
}

/// The stored password, or empty when there is none or it was entered for another server or
/// user name: a password is never sent anywhere but where it was typed for.
std::string LoadWebDavPassword(std::string_view origin, std::string_view user) {
    std::scoped_lock lock{webdav_secret_mutex};
    std::string text;
    if (!ReadWholeFile(WebDavSecretPath(), text)) {
        return {};
    }
    const auto json = nlohmann::json::parse(text, nullptr, false);
    if (!json.is_object() || json.value("account", std::string{}) != WebDavAccount(origin, user)) {
        return {};
    }
#ifdef _WIN32
    const auto it = json.find("protected_password");
    if (it == json.end() || !it->is_string()) {
        return {};
    }
    return UnprotectSecret(it->get<std::string>()).value_or(std::string{});
#else
    const auto it = json.find("password");
    return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
#endif
}

bool IsHexDigit(char c) {
    return std::isxdigit(static_cast<unsigned char>(c)) != 0;
}

std::string PercentDecode(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && IsHexDigit(text[i + 1]) &&
            IsHexDigit(text[i + 2])) {
            out += static_cast<char>(std::stoi(std::string{text.substr(i + 1, 2)}, nullptr, 16));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

/// Encodes a path typed by the player, keeping '/' and escapes already in it.
std::string EncodePath(std::string_view path) {
    std::string out;
    for (std::size_t i = 0; i < path.size(); ++i) {
        const char c = path[i];
        const auto u = static_cast<unsigned char>(c);
        const bool escape = c == '%' && i + 2 < path.size() && IsHexDigit(path[i + 1]) &&
                            IsHexDigit(path[i + 2]);
        if (std::isalnum(u) || escape || std::string_view{"/-._~!$&'()*+,;=:@"}.find(c) !=
                                              std::string_view::npos) {
            out += c;
        } else {
            out += fmt::format("%{:02X}", u);
        }
    }
    return out;
}

/// True for a host on this network: loopback, private and link-local addresses, a name with
/// no dot (a NAS's name on the home network) and .local or .home.arpa names.
bool IsLocalHost(std::string host) {
    for (auto& c : host) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (host.starts_with('[')) {
        // IPv6: loopback, unique local (fc00::/7) and link-local (fe80::/10).
        const auto inner = host.substr(1, host.size() - 2);
        return inner == "::1" || inner.starts_with("fc") || inner.starts_with("fd") ||
               inner.starts_with("fe8") || inner.starts_with("fe9") ||
               inner.starts_with("fea") || inner.starts_with("feb");
    }
    if (host == "localhost" || host.ends_with(".local") || host.ends_with(".home.arpa")) {
        return true;
    }
    std::array<int, 4> octets{};
    std::size_t index = 0;
    std::size_t start = 0;
    bool numeric = true;
    while (numeric && index < 4) {
        const auto end = host.find('.', start);
        const auto part = host.substr(start, end == std::string::npos ? end : end - start);
        // "010" may be read as octal (8): such an address can't be trusted to be private.
        if (part.size() > 1 && part.front() == '0') {
            return false;
        }
        if (part.empty() || part.size() > 3 ||
            !std::all_of(part.begin(), part.end(),
                         [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
            numeric = false;
            break;
        }
        octets[index++] = std::stoi(part);
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    if (numeric && index == 4 && host.find('.', start) == std::string::npos) {
        const auto [a, b, c, d] = octets;
        return a == 127 || a == 10 || (a == 172 && b >= 16 && b <= 31) ||
               (a == 192 && b == 168) || (a == 169 && b == 254);
    }
    // A single-label name: a device on the home network ("diskstation"). Never a number in
    // disguise: "134744072" and "0x08080808" are both 8.8.8.8 to the resolver, and every such
    // form starts with a digit.
    return !host.empty() && host.find('.') == std::string::npos &&
           !std::isdigit(static_cast<unsigned char>(host.front()));
}

std::string DescribeWebDavFailure(const httplib::Result& result, std::string_view action) {
    // A refused certificate ends the request before any reply: check for it first.
    if (result.error() == httplib::Error::SSLServerVerification ||
        result.error() == httplib::Error::SSLServerHostnameVerification) {
        return "The WebDAV server's security certificate is not trusted by this computer, so "
               "Lichii won't send it your password. Give the server a certificate from a "
               "trusted authority (Let's Encrypt, or the NAS maker's own service).";
    }
    if (!result) {
        return fmt::format("Could not reach the WebDAV server to {} ({}).", action,
                           httplib::to_string(result.error()));
    }
    switch (result->status) {
    case 401:
        return "The WebDAV server refused the user name or password.";
    case 409:
        return "The folder at the WebDAV address doesn't exist. Check the address in Settings.";
    case 403:
        return fmt::format("The WebDAV server does not allow Lichii to {}.", action);
    case 301:
    case 302:
    case 307:
    case 308:
        return "The WebDAV server sent Lichii to another address. Check the address in "
               "Settings (it may need https:// or a different path).";
    case 507:
        return "The WebDAV server is out of space.";
    default:
        return fmt::format("The WebDAV server could not {} (HTTP {}).", action, result->status);
    }
}

/// The last path segment of every <href> in a PROPFIND reply, decoded.
std::vector<std::string> ListedNames(std::string_view xml) {
    std::vector<std::string> names;
    std::size_t pos = 0;
    while ((pos = xml.find("href>", pos)) != std::string_view::npos) {
        const auto at = pos;
        const auto content = at + 5;
        pos = content;
        // An opening tag: "<href>" or "<prefix:href>", not "</d:href>" or text that says href>.
        const auto tag = at == 0 ? std::string_view::npos : xml.rfind('<', at - 1);
        if (tag == std::string_view::npos) {
            continue;
        }
        const auto prefix = xml.substr(tag + 1, at - tag - 1);
        if (!prefix.empty() &&
            (prefix.back() != ':' ||
             !std::all_of(prefix.begin(), prefix.end() - 1, [](char c) {
                 return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
             }))) {
            continue;
        }
        const auto end = xml.find('<', content);
        if (end == std::string_view::npos) {
            break;
        }
        auto href = xml.substr(content, end - content);
        while (!href.empty() && (href.back() == '/' || std::isspace(static_cast<unsigned char>(
                                                           href.back())))) {
            href.remove_suffix(1);
        }
        names.push_back(PercentDecode(href.substr(href.rfind('/') + 1)));
    }
    return names;
}

/// Reads a small reply, refusing one larger than max_bytes.
httplib::Result GetCapped(httplib::Client& client, const std::string& path, std::string& body,
                          std::size_t max_bytes, bool& too_large) {
    body.clear();
    too_large = false;
    return client.Get(path, httplib::Headers{}, [&](const char* data, std::size_t length) {
        if (body.size() + length > max_bytes) {
            too_large = true;
            return false;
        }
        body.append(data, length);
        return true;
    });
}

httplib::Client MakeWebDavClient(const std::string& origin, const std::string& user,
                                 const std::string& password, int timeout_seconds) {
    auto client = MakeClient(origin, timeout_seconds);
    if (!user.empty() || !password.empty()) {
        client.set_basic_auth(user, password);
    }
    // A redirect would resend the password wherever the server points: never follow one.
    client.set_follow_location(false);
    return client;
}

httplib::Result Propfind(httplib::Client& client, const std::string& path, int depth) {
    // Listings arrive whole: cap them while reading, not after.
    client.set_payload_max_length(MaxListingBytes);
    httplib::Request request;
    request.method = "PROPFIND";
    request.path = path;
    request.set_header("Depth", std::to_string(depth));
    request.set_header("Content-Type", "application/xml; charset=utf-8");
    request.body = R"(<?xml version="1.0" encoding="utf-8"?>)"
                   R"(<d:propfind xmlns:d="DAV:"><d:prop><d:resourcetype/></d:prop></d:propfind>)";
    return client.send(request);
}

} // namespace

WebDavStore::WebDavStore(std::string origin_, std::string path_, std::string user_,
                         std::string password_)
    : origin{std::move(origin_)}, folder{std::move(path_) + std::string{WebDavFolder}},
      user{std::move(user_)}, password{std::move(password_)} {}

std::string WebDavStore::FilePath(u64 title_id, std::string_view suffix) const {
    return folder + TitleName(title_id) + std::string{suffix};
}

StoreResult WebDavStore::EnsureFolder() {
    if (folder_ready) {
        return {};
    }
    auto client = MakeWebDavClient(origin, user, password, TimeoutSeconds);
    httplib::Request request;
    request.method = "MKCOL";
    request.path = folder;
    const auto result = client.send(request);
    // 405: the folder is already there.
    if (!result || (result->status != 201 && result->status != 405)) {
        return StoreResult::Fail(DescribeWebDavFailure(result, "create the Lichii Save Sync folder"));
    }
    folder_ready = true;
    return {};
}

StoreResult WebDavStore::GetMeta(u64 title_id, std::optional<RemoteMeta>& meta) {
    meta.reset();
    auto client = MakeWebDavClient(origin, user, password, TimeoutSeconds);
    std::string body;
    bool too_large = false;
    const auto result = GetCapped(client, FilePath(title_id, ".json"), body, MaxListingBytes,
                                  too_large);
    if (result && result->status == 404) {
        return {};
    }
    if (too_large) {
        return StoreResult::Fail("The synced save information on the WebDAV server is damaged.");
    }
    if (!result || result->status != 200) {
        return StoreResult::Fail(DescribeWebDavFailure(result, "read the synced save"));
    }
    meta = MetaFromJson(nlohmann::json::parse(body, nullptr, false));
    if (!meta) {
        return StoreResult::Fail("The synced save information on the WebDAV server is damaged.");
    }
    return {};
}

StoreResult WebDavStore::Download(u64 title_id, std::string& blob) {
    auto client = MakeWebDavClient(origin, user, password, TransferTimeoutSeconds);
    bool too_large = false;
    const auto result = GetCapped(client, FilePath(title_id, ".lsave"), blob, MaxSaveBytes,
                                  too_large);
    if (too_large) {
        blob.clear();
        return StoreResult::Fail("The synced save is larger than Lichii accepts (1 GiB).");
    }
    if (!result || result->status != 200) {
        blob.clear();
        return StoreResult::Fail(DescribeWebDavFailure(result, "download the save"));
    }
    return {};
}

StoreResult WebDavStore::Upload(u64 title_id, const RemoteMeta& meta, const std::string& blob) {
    if (auto ready = EnsureFolder(); !ready.ok) {
        return ready;
    }
    // The blob goes first and the information after it, as in the folder store: a reader that
    // sees new information with an old blob finds the hash wrong and waits.
    auto client = MakeWebDavClient(origin, user, password, TransferTimeoutSeconds);
    const auto put = client.Put(FilePath(title_id, ".lsave"), blob, "application/octet-stream");
    if (!put || (put->status != 200 && put->status != 201 && put->status != 204)) {
        return StoreResult::Fail(DescribeWebDavFailure(put, "upload the save"));
    }
    const auto info = client.Put(FilePath(title_id, ".json"), MetaToJson(meta).dump(2),
                                 "application/json");
    if (!info || (info->status != 200 && info->status != 201 && info->status != 204)) {
        return StoreResult::Fail(DescribeWebDavFailure(info, "upload the save information"));
    }
    return {};
}

StoreResult WebDavStore::List(std::vector<u64>& title_ids) {
    title_ids.clear();
    auto client = MakeWebDavClient(origin, user, password, TimeoutSeconds);
    const auto result = Propfind(client, folder, 1);
    if (result && result->status == 404) {
        // Nothing synced yet.
        return {};
    }
    if (!result || result->status != 207) {
        return StoreResult::Fail(DescribeWebDavFailure(result, "list synced saves"));
    }
    folder_ready = true;
    for (const auto& name : ListedNames(result->body)) {
        if (const auto title = TitleFromName(name, ".json")) {
            title_ids.push_back(*title);
        }
    }
    std::sort(title_ids.begin(), title_ids.end());
    title_ids.erase(std::unique(title_ids.begin(), title_ids.end()), title_ids.end());
    return {};
}

std::string WebDavStore::Where() const {
    const auto scheme_end = origin.find("://");
    return fmt::format("WebDAV ({})", scheme_end == std::string::npos
                                          ? origin
                                          : origin.substr(scheme_end + 3));
}

namespace WebDav {

std::optional<Address> ParseAddress(std::string_view url, std::string& error) {
    while (!url.empty() && std::isspace(static_cast<unsigned char>(url.front()))) {
        url.remove_prefix(1);
    }
    while (!url.empty() && std::isspace(static_cast<unsigned char>(url.back()))) {
        url.remove_suffix(1);
    }
    std::string lower{url.substr(0, 8)};
    for (auto& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    bool secure = false;
    if (lower.starts_with("https://")) {
        secure = true;
        url.remove_prefix(8);
    } else if (lower.starts_with("http://")) {
        url.remove_prefix(7);
    } else {
        error = "Enter the WebDAV address starting with https://";
        return std::nullopt;
    }
    const auto path_start = url.find_first_of("/?#");
    const auto authority = url.substr(0, path_start);
    std::string_view path = path_start == std::string_view::npos ? "/" : url.substr(path_start);
    if (const auto query = path.find_first_of("?#"); query != std::string_view::npos) {
        if (query == 0) {
            path = "/";
        } else {
            path = path.substr(0, query);
        }
    }
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        error = authority.empty() ? "The WebDAV address has no server name."
                                  : "Put the user name in its own field, not in the address.";
        return std::nullopt;
    }
    // Split off the port, minding IPv6 literals in brackets.
    std::string_view host = authority;
    std::string_view port;
    if (host.starts_with('[')) {
        const auto close = host.find(']');
        if (close == std::string_view::npos) {
            error = "The WebDAV address is not valid.";
            return std::nullopt;
        }
        if (close + 1 < host.size()) {
            if (host[close + 1] != ':') {
                error = "The WebDAV address is not valid.";
                return std::nullopt;
            }
            port = host.substr(close + 2);
        }
        host = host.substr(0, close + 1);
    } else if (const auto colon = host.rfind(':'); colon != std::string_view::npos) {
        port = host.substr(colon + 1);
        host = host.substr(0, colon);
    }
    if (host.empty() || port.size() > 5 ||
        !std::all_of(port.begin(), port.end(),
                     [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }) ||
        (!port.empty() && (std::stoi(std::string{port}) < 1 ||
                           std::stoi(std::string{port}) > 65535)) ||
        host.find_first_of(" \t\\\"<>") != std::string_view::npos) {
        error = "The WebDAV address is not valid.";
        return std::nullopt;
    }
    if (!secure && !IsLocalHost(std::string{host})) {
        error = "Use an https:// address: plain http would send your password unprotected "
                "over the internet. (http:// is allowed only for a server on your own network.)";
        return std::nullopt;
    }
    Address address;
    address.host = std::string{host};
    address.origin = fmt::format("{}://{}", secure ? "https" : "http", authority);
    address.path = EncodePath(path);
    if (!address.path.starts_with('/')) {
        address.path.insert(0, 1, '/');
    }
    if (!address.path.ends_with('/')) {
        address.path += '/';
    }
    // "..", once decoded, would step outside the folder the player named.
    if (PercentDecode(address.path).find("/../") != std::string::npos) {
        error = "The WebDAV address is not valid.";
        return std::nullopt;
    }
    return address;
}

bool HasPassword(const std::string& url, const std::string& user) {
    std::string error;
    const auto address = ParseAddress(url, error);
    return address && !LoadWebDavPassword(address->origin, user).empty();
}

StoreResult SavePassword(const std::string& url, const std::string& user,
                         const std::string& password) {
    std::string error;
    const auto address = ParseAddress(url, error);
    if (!address) {
        return StoreResult::Fail(error.empty() ? "Enter the server address first." : error);
    }
    std::scoped_lock lock{webdav_secret_mutex};
    nlohmann::json json = nlohmann::json::object();
    json["account"] = WebDavAccount(address->origin, user);
#ifdef _WIN32
    const auto sealed = ProtectSecret(password);
    if (!sealed) {
        return StoreResult::Fail("Lichii could not encrypt the WebDAV password.");
    }
    json["protected_password"] = *sealed;
#else
    json["password"] = password;
#endif
    if (!WriteFileAtomic(WebDavSecretPath(), json.dump(), true)) {
        return StoreResult::Fail("Lichii could not store the WebDAV password.");
    }
    return {};
}

void ForgetPassword() {
    std::scoped_lock lock{webdav_secret_mutex};
    std::error_code ec;
    std::filesystem::remove(WebDavSecretPath(), ec);
}

StoreResult TestConnection(const std::string& url, const std::string& user) {
    std::string error;
    const auto address = ParseAddress(url, error);
    if (!address) {
        return StoreResult::Fail(error);
    }
    const auto password = LoadWebDavPassword(address->origin, user);
    if (!user.empty() && password.empty()) {
        return StoreResult::Fail("Enter the password for this server and user name.");
    }
    auto client = MakeWebDavClient(address->origin, user, password, TimeoutSeconds);
    const auto result = Propfind(client, address->path, 0);
    if (result && result->status == 404) {
        return StoreResult::Fail("There is no folder at that WebDAV address.");
    }
    if (!result || result->status != 207) {
        return StoreResult::Fail(DescribeWebDavFailure(result, "open the folder"));
    }
    return {};
}

} // namespace WebDav

std::unique_ptr<Store> MakeConfiguredStore(std::string& error) {
    const auto& backend = Settings::values.save_sync_backend.GetValue();
    // A local network sync is a folder Syncthing shares between the devices.
    if (backend == "folder" || backend == "lan") {
        const auto& folder = Settings::values.save_sync_folder.GetValue();
        if (folder.empty()) {
            error = "Choose a save sync folder in Settings > Filesystem.";
            return nullptr;
        }
        return std::make_unique<FolderStore>(FS::ToU8String(folder));
    }
    if (backend == "google_drive") {
        const auto id = GoogleDrive::ClientId();
        const auto secret = GoogleDrive::ClientSecret();
        if (id.empty() || secret.empty()) {
            error = "Enter the Google OAuth client in Settings > Filesystem > Save Sync.";
            return nullptr;
        }
        if (!GoogleDrive::IsSignedIn()) {
            error = "Sign in to Google Drive in Settings > Filesystem > Save Sync.";
            return nullptr;
        }
        return std::make_unique<GoogleDriveStore>(id, secret);
    }
    if (backend == "webdav") {
        const auto& url = Settings::values.save_sync_webdav_url.GetValue();
        if (url.empty()) {
            error = "Enter the WebDAV address in Settings > Filesystem > Save Sync.";
            return nullptr;
        }
        const auto address = WebDav::ParseAddress(url, error);
        if (!address) {
            return nullptr;
        }
        const auto& user = Settings::values.save_sync_webdav_user.GetValue();
        auto password = LoadWebDavPassword(address->origin, user);
        if (!user.empty() && password.empty()) {
            error = "Enter the WebDAV password in Settings > Filesystem > Save Sync.";
            return nullptr;
        }
        return std::make_unique<WebDavStore>(address->origin, address->path, user,
                                             std::move(password));
    }
    error = fmt::format("Unknown save sync storage '{}'.", backend);
    return nullptr;
}

} // namespace SaveSync
