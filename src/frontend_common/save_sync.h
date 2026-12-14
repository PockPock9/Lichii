// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "common/uuid.h"
#include "frontend_common/save_sync_store.h"

namespace SaveSync {

/// A game's save as files: "account/<relative path>" and "device/<relative path>" to contents.
/// The account save is the current profile's; profiles differ between devices, so the synced
/// save belongs to the game, and each device applies it to the profile playing.
struct Snapshot {
    std::map<std::string, std::string> files;
    /// Newest modification time among the files, in ms since the Unix epoch.
    s64 modified_ms{};

    bool Empty() const {
        return files.empty();
    }
};

enum class Outcome {
    /// Neither this device nor the store has a save for the game.
    NoSave,
    UpToDate,
    Downloaded,
    Uploaded,
    /// The store's copy could not be used yet (a sync app still copying it); local save kept.
    Skipped,
    Failed,
    /// Another device's save would replace this one: the player decides (Result::offer).
    NeedsChoice,
    /// This device's save would be sent, but the sync was told not to upload without the
    /// player's OK (Result::offer describes both saves). Nothing changed.
    UploadPending,
};

/// A save from another device that the player must accept before it replaces this one.
struct Offer {
    /// Both sides changed since they last matched (or never matched): taking either loses the
    /// other's progress. False when only the other device's save changed.
    bool conflict{};
    /// This device has no save for the game yet.
    bool local_empty{};
    /// The device that uploaded the store's save.
    std::string device;
    /// Newest file times of the store's save and of this device's, in ms since the Unix epoch.
    s64 remote_modified_ms{};
    s64 local_modified_ms{};
};

/// The player's answer to an Offer.
enum class Choice {
    /// Replace this device's save with the store's. This device's save is backed up.
    UseRemote,
    /// Keep this device's save and upload it over the store's, which is backed up.
    KeepLocal,
    /// Change nothing now; the offer comes back at the next sync.
    Later,
};

struct Result {
    Outcome outcome{Outcome::Failed};
    /// What happened, for the log and the UI.
    std::string message;
    /// Both sides had changed; the side not kept was backed up.
    bool conflict{};
    /// Set with Outcome::NeedsChoice.
    std::optional<Offer> offer;
};

/// Brings this device's save for the game and the store's copy together. Sends this device's
/// save when only it changed. When the store's save would replace this device's (another device
/// changed it, or both did), nothing changes without a choice: with none, the result is
/// NeedsChoice with the offer to show; call again with the player's choice. Without may_upload,
/// a save that only this device changed is not sent either: the result is UploadPending. Thread
/// safe; blocks on file and network I/O.
Result SyncTitle(Store& store, u64 title_id, const Common::UUID& user,
                 std::optional<Choice> choice = std::nullopt, bool may_upload = true);

/// What a sync of every game did.
struct Summary {
    int uploaded{};
    int downloaded{};
    int up_to_date{};
    int skipped{};
    int failed{};
    int conflicts{};
    /// Saves from another device waiting for the player's choice when the game starts.
    int needs_choice{};
    /// Saves changed on this device that were not sent (SyncAll without may_upload).
    int upload_pending{};
    /// The first failure's message, for the UI; the log has them all.
    std::string first_error;
    /// The store could not even list its saves (offline, signed out...).
    bool store_failed{};
    /// Saves the store holds, and where it is (Store::Where): another device's saves only show
    /// up here when both use the same folder or Google account.
    int in_store{};
    std::string where;
};

/// Syncs every game with a save on this device for the user, or in the store, one after the
/// other. Skips the game that is running (see SetRunningTitle). stop ends it between games.
/// Without may_upload, saves changed on this device stay unsent (Summary::upload_pending).
Summary SyncAll(Store& store, const Common::UUID& user, std::stop_token stop = {},
                bool may_upload = true);

/// Games on this device with an account save for the user, or a device save.
std::vector<u64> LocalTitles(const Common::UUID& user);

/// The game whose save is in use, 0 for none. A sync of every game leaves it alone, so a
/// download can never change files a running game has open.
void SetRunningTitle(u64 title_id);

/// The last sync's outcome in words, for Settings; nullopt before the first sync this session.
struct Status {
    s64 time_ms{};
    std::string text;
    bool failed{};
};
std::optional<Status> LastStatus();
std::string DescribeSummary(const Summary& summary);

/// Content hash of a snapshot, empty for an empty one.
std::string HashSnapshot(const Snapshot& snapshot);

/// The snapshot as one blob, and back. Unpack rejects malformed blobs and any path that would
/// leave the save folder.
std::string PackSnapshot(const Snapshot& snapshot);
std::optional<Snapshot> UnpackSnapshot(std::string_view blob);

/// This computer's name, recorded with uploads.
std::string DeviceName();

} // namespace SaveSync
