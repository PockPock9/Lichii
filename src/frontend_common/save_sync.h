// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>
#include <optional>
#include <string>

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
};

struct Result {
    Outcome outcome{Outcome::Failed};
    /// What happened, for the log and the status bar.
    std::string message;
    /// Both sides changed since the last sync; the older side was backed up.
    bool conflict{};
};

/// Brings this device's save for the game and the store's copy together: takes the store's
/// when only it changed, sends this device's when only it changed, and when both changed keeps
/// the newest and backs up the other. Thread safe; blocks on file and network I/O.
Result SyncTitle(Store& store, u64 title_id, const Common::UUID& user);

/// Content hash of a snapshot, empty for an empty one.
std::string HashSnapshot(const Snapshot& snapshot);

/// The snapshot as one blob, and back. Unpack rejects malformed blobs and any path that would
/// leave the save folder.
std::string PackSnapshot(const Snapshot& snapshot);
std::optional<Snapshot> UnpackSnapshot(std::string_view blob);

/// This computer's name, recorded with uploads.
std::string DeviceName();

} // namespace SaveSync
