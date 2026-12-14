// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <optional>
#include <stop_token>
#include <QFutureWatcher>
#include <QWidget>

#include "frontend_common/save_sync.h"
#include "frontend_common/save_sync_store.h"
#include "lichii/spotlight/sync_status.h"

class QCheckBox;
class QComboBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QToolButton;

namespace Ui {
class ConfigureFilesystem;
}

class ConfigureFilesystem : public QWidget {
    Q_OBJECT

public:
    explicit ConfigureFilesystem(QWidget* parent = nullptr);
    ~ConfigureFilesystem() override;

    void ApplyConfiguration();

private:
    void changeEvent(QEvent* event) override;
    // The sign-in can finish while the page is hidden, or in another Lichii window: refresh
    // the save sync status whenever the page shows.
    void showEvent(QShowEvent* event) override;

    void RetranslateUI();
    void SetConfiguration();

    enum class DirectoryTarget {
        NAND,
        SD,
        Save,
        Gamecard,
        Dump,
        Load,
    };

    void SetDirectory(DirectoryTarget target, QLineEdit* edit);
    void SetSaveDirectory();
    void PromptSaveMigration(const QString& from_path, const QString& to_path);
    void ResetMetadata();
    void UpdateEnabledControls();

    void BuildSaveSync();
    void UpdateSaveSyncControls();
    void OnGoogleSignInClicked();
    void OnSyncNowClicked();
    void OnWebDavTestClicked();
    void ApplySaveSyncSettings();
    void UpdateLastSyncText();

    std::unique_ptr<Ui::ConfigureFilesystem> ui;

    QGroupBox* save_sync_group{};
    QCheckBox* save_sync_enabled{};
    QCheckBox* save_sync_ask_upload{};
    QComboBox* save_sync_backend{};
    QLabel* save_sync_folder_label{};
    QLineEdit* save_sync_folder{};
    QToolButton* save_sync_folder_button{};
    QLabel* webdav_url_label{};
    QLineEdit* webdav_url{};
    QLabel* webdav_user_label{};
    QLineEdit* webdav_user{};
    QLabel* webdav_password_label{};
    QLineEdit* webdav_password{};
    Spotlight::SyncBadge* webdav_badge{};
    QLabel* webdav_status{};
    QPushButton* webdav_test{};
    QLabel* google_client_id_label{};
    QLineEdit* google_client_id{};
    QLabel* google_client_secret_label{};
    QLineEdit* google_client_secret{};
    QLabel* google_status{};
    Spotlight::SyncBadge* google_badge{};
    Spotlight::SyncBadge* save_sync_badge{};
    QPushButton* google_sign_in{};
    QLabel* save_sync_help{};
    QLabel* save_sync_folder_hint{};
    QLabel* save_sync_last{};
    QPushButton* save_sync_now{};
    QFutureWatcher<SaveSync::Summary> sync_now_watcher;
    QFutureWatcher<SaveSync::StoreResult> google_watcher;
    QFutureWatcher<SaveSync::StoreResult> webdav_watcher;
    /// The last connection check, until the address or account is edited.
    std::optional<SaveSync::StoreResult> webdav_result;
    std::optional<std::stop_source> google_sign_in_stop;
};
