// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <filesystem>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QLocale>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFileDialog>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QToolButton>
#include <QUrl>
#include <QtConcurrentRun>
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/qt_compat.h"
#include "qt_common/util/game.h"
#include "ui_configure_filesystem.h"
#include "lichii/configuration/configure_filesystem.h"

ConfigureFilesystem::ConfigureFilesystem(QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::ConfigureFilesystem>()) {
    ui->setupUi(this);
    BuildSaveSync();
    SetConfiguration();

    connect(ui->nand_directory_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::NAND, ui->nand_directory_edit); });
    connect(ui->sdmc_directory_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::SD, ui->sdmc_directory_edit); });
    connect(ui->save_directory_button, &QToolButton::pressed, this, [this] { SetSaveDirectory(); });
    connect(ui->gamecard_path_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::Gamecard, ui->gamecard_path_edit); });
    connect(ui->dump_path_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::Dump, ui->dump_path_edit); });
    connect(ui->load_path_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::Load, ui->load_path_edit); });

    connect(ui->reset_game_list_cache, &QPushButton::pressed, this,
            &ConfigureFilesystem::ResetMetadata);

    connect(ui->gamecard_inserted, &QCheckBox::STATE_CHANGED, this,
            &ConfigureFilesystem::UpdateEnabledControls);
    connect(ui->gamecard_current_game, &QCheckBox::STATE_CHANGED, this,
            &ConfigureFilesystem::UpdateEnabledControls);
}

ConfigureFilesystem::~ConfigureFilesystem() {
    // A running connection check holds only copies of what it needs: let it finish unwatched.
    // The sign-in owns copies of everything it uses; stop it waiting for the browser.
    if (google_sign_in_stop) {
        google_sign_in_stop->request_stop();
    }
}

void ConfigureFilesystem::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigureFilesystem::showEvent(QShowEvent* event) {
    UpdateSaveSyncControls();
    QWidget::showEvent(event);
}

void ConfigureFilesystem::SetConfiguration() {
    ui->nand_directory_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::NANDDir)));
    ui->sdmc_directory_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::SDMCDir)));
    ui->save_directory_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::SaveDir)));
    ui->gamecard_path_edit->setText(
        QString::fromStdString(Settings::values.gamecard_path.GetValue()));
    ui->dump_path_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::DumpDir)));
    ui->load_path_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::LoadDir)));

    ui->gamecard_inserted->setChecked(Settings::values.gamecard_inserted.GetValue());
    ui->gamecard_current_game->setChecked(Settings::values.gamecard_current_game.GetValue());
    ui->dump_exefs->setChecked(Settings::values.dump_exefs.GetValue());
    ui->dump_nso->setChecked(Settings::values.dump_nso.GetValue());

    ui->cache_game_list->setChecked(UISettings::values.cache_game_list.GetValue());

    save_sync_enabled->setChecked(Settings::values.save_sync_enabled.GetValue());
    save_sync_ask_upload->setChecked(Settings::values.save_sync_ask_upload.GetValue());
    save_sync_backend->setCurrentIndex(std::max(
        0, save_sync_backend->findData(
               QString::fromStdString(Settings::values.save_sync_backend.GetValue()))));
    save_sync_folder->setText(QString::fromStdString(Settings::values.save_sync_folder.GetValue()));
    google_client_id->setText(
        QString::fromStdString(Settings::values.save_sync_google_client_id.GetValue()));
    google_client_secret->setText(
        QString::fromStdString(Settings::values.save_sync_google_client_secret.GetValue()));
    webdav_url->setText(QString::fromStdString(Settings::values.save_sync_webdav_url.GetValue()));
    webdav_user->setText(
        QString::fromStdString(Settings::values.save_sync_webdav_user.GetValue()));
    webdav_password->clear();

    UpdateEnabledControls();
    UpdateSaveSyncControls();
}

void ConfigureFilesystem::ApplyConfiguration() {
    Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir,
                            ui->nand_directory_edit->text().toStdString());
    Common::FS::SetEdenPath(Common::FS::EdenPath::SDMCDir,
                            ui->sdmc_directory_edit->text().toStdString());
    Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir,
                            ui->save_directory_edit->text().toStdString());
    Common::FS::SetEdenPath(Common::FS::EdenPath::DumpDir,
                            ui->dump_path_edit->text().toStdString());
    Common::FS::SetEdenPath(Common::FS::EdenPath::LoadDir,
                            ui->load_path_edit->text().toStdString());

    Settings::values.gamecard_inserted = ui->gamecard_inserted->isChecked();
    Settings::values.gamecard_current_game = ui->gamecard_current_game->isChecked();
    Settings::values.dump_exefs = ui->dump_exefs->isChecked();
    Settings::values.dump_nso = ui->dump_nso->isChecked();

    UISettings::values.cache_game_list = ui->cache_game_list->isChecked();

    ApplySaveSyncSettings();
}

void ConfigureFilesystem::ApplySaveSyncSettings() {
    Settings::values.save_sync_enabled = save_sync_enabled->isChecked();
    Settings::values.save_sync_ask_upload = save_sync_ask_upload->isChecked();
    Settings::values.save_sync_backend = save_sync_backend->currentData().toString().toStdString();
    Settings::values.save_sync_folder = save_sync_folder->text().toStdString();
    Settings::values.save_sync_google_client_id = google_client_id->text().trimmed().toStdString();
    Settings::values.save_sync_google_client_secret =
        google_client_secret->text().trimmed().toStdString();
    Settings::values.save_sync_webdav_url = webdav_url->text().trimmed().toStdString();
    Settings::values.save_sync_webdav_user = webdav_user->text().trimmed().toStdString();
    // The field shows nothing once a password is stored: a typed one replaces it, an empty
    // field keeps it. Clearing the user name signs out.
    if (!webdav_password->text().isEmpty()) {
        const auto saved = SaveSync::WebDav::SavePassword(
            Settings::values.save_sync_webdav_url.GetValue(),
            Settings::values.save_sync_webdav_user.GetValue(),
            webdav_password->text().toStdString());
        if (saved.ok) {
            webdav_password->clear();
        } else {
            // Kept in the field, so fixing the address doesn't mean typing it again.
            QMessageBox::warning(this, tr("WebDAV"), QString::fromStdString(saved.error));
        }
    } else if (webdav_user->text().trimmed().isEmpty()) {
        SaveSync::WebDav::ForgetPassword();
    }
}

void ConfigureFilesystem::BuildSaveSync() {
    save_sync_group = new QGroupBox(tr("Save Sync"), this);
    auto* grid = new QGridLayout(save_sync_group);

    save_sync_enabled = new QCheckBox(tr("Sync game saves between devices"), save_sync_group);
    save_sync_enabled->setObjectName(QStringLiteral("save_sync_enabled"));
    grid->addWidget(save_sync_enabled, 0, 0, 1, 3);

    save_sync_ask_upload =
        new QCheckBox(tr("Ask before uploading a save when a game stops"), save_sync_group);
    save_sync_ask_upload->setObjectName(QStringLiteral("save_sync_ask_upload"));
    save_sync_ask_upload->setToolTip(
        tr("A game that was only opened, or one you don't want to keep, then never replaces "
           "the save from your other computer. Sync now still uploads every changed save."));
    grid->addWidget(save_sync_ask_upload, 1, 0, 1, 3);

    grid->addWidget(new QLabel(tr("Store saves in"), save_sync_group), 2, 0);
    save_sync_backend = new QComboBox(save_sync_group);
    save_sync_backend->setObjectName(QStringLiteral("save_sync_backend"));
    save_sync_backend->addItem(tr("Google Drive"), QStringLiteral("google_drive"));
    save_sync_backend->addItem(tr("Local network (Wi-Fi), no cloud"), QStringLiteral("lan"));
    save_sync_backend->addItem(tr("Cloud folder (iCloud Drive, OneDrive, Dropbox)"),
                               QStringLiteral("folder"));
    save_sync_backend->addItem(tr("WebDAV (Nextcloud, NAS, Koofr...)"), QStringLiteral("webdav"));
    // The longest choice would set the page's narrowest width; the combo elides it instead.
    save_sync_backend->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    save_sync_backend->setMinimumContentsLength(12);
    grid->addWidget(save_sync_backend, 2, 1, 1, 2);

    save_sync_folder_label = new QLabel(tr("Folder"), save_sync_group);
    grid->addWidget(save_sync_folder_label, 3, 0);
    save_sync_folder = new QLineEdit(save_sync_group);
    save_sync_folder->setObjectName(QStringLiteral("save_sync_folder"));
    grid->addWidget(save_sync_folder, 3, 1);
    save_sync_folder_button = new QToolButton(save_sync_group);
    save_sync_folder_button->setText(QStringLiteral("..."));
    grid->addWidget(save_sync_folder_button, 3, 2);

    webdav_url_label = new QLabel(tr("Server address"), save_sync_group);
    grid->addWidget(webdav_url_label, 4, 0);
    webdav_url = new QLineEdit(save_sync_group);
    webdav_url->setObjectName(QStringLiteral("save_sync_webdav_url"));
    webdav_url->setPlaceholderText(
        QStringLiteral("https://cloud.example.com/remote.php/dav/files/you/"));
    grid->addWidget(webdav_url, 4, 1, 1, 2);

    webdav_user_label = new QLabel(tr("User name"), save_sync_group);
    grid->addWidget(webdav_user_label, 5, 0);
    webdav_user = new QLineEdit(save_sync_group);
    webdav_user->setObjectName(QStringLiteral("save_sync_webdav_user"));
    grid->addWidget(webdav_user, 5, 1, 1, 2);

    webdav_password_label = new QLabel(tr("Password"), save_sync_group);
    grid->addWidget(webdav_password_label, 6, 0);
    webdav_password = new QLineEdit(save_sync_group);
    webdav_password->setEchoMode(QLineEdit::Password);
    grid->addWidget(webdav_password, 6, 1, 1, 2);

    google_client_id_label = new QLabel(tr("OAuth client ID"), save_sync_group);
    grid->addWidget(google_client_id_label, 7, 0);
    google_client_id = new QLineEdit(save_sync_group);
    google_client_id->setObjectName(QStringLiteral("save_sync_google_client_id"));
    google_client_id->setPlaceholderText(QStringLiteral("…apps.googleusercontent.com"));
    grid->addWidget(google_client_id, 7, 1, 1, 2);

    google_client_secret_label = new QLabel(tr("OAuth client secret"), save_sync_group);
    grid->addWidget(google_client_secret_label, 8, 0);
    google_client_secret = new QLineEdit(save_sync_group);
    google_client_secret->setObjectName(QStringLiteral("save_sync_google_client_secret"));
    google_client_secret->setEchoMode(QLineEdit::Password);
    grid->addWidget(google_client_secret, 8, 1, 1, 2);

    // The status rows lead with save sync's badge: it spins while busy and checks off when done.
    const auto status_row = [&](Spotlight::SyncBadge*& badge, QLabel*& label, int row) {
        auto* line = new QHBoxLayout;
        line->setSpacing(10);
        badge = new Spotlight::SyncBadge(26, save_sync_group);
        label = new QLabel(save_sync_group);
        label->setWordWrap(true);
        label->setTextFormat(Qt::PlainText);
        line->addWidget(badge, 0, Qt::AlignVCenter);
        line->addWidget(label, 1);
        grid->addLayout(line, row, 0, 1, 2);
    };
    status_row(google_badge, google_status, 9);
    google_sign_in = new QPushButton(save_sync_group);
    grid->addWidget(google_sign_in, 9, 2);

    status_row(webdav_badge, webdav_status, 10);
    webdav_test = new QPushButton(tr("Check connection"), save_sync_group);
    grid->addWidget(webdav_test, 10, 2);

    status_row(save_sync_badge, save_sync_last, 11);
    save_sync_last->setTextInteractionFlags(Qt::TextSelectableByMouse);
    save_sync_now = new QPushButton(tr("Sync now"), save_sync_group);
    grid->addWidget(save_sync_now, 11, 2);

    save_sync_help = new QLabel(save_sync_group);
    save_sync_help->setWordWrap(true);
    save_sync_help->setText(
        tr("When you stop a game you saved in, Lichii asks before uploading its save; a game "
           "you only opened sends nothing. With asking off, saves upload on their own, also "
           "while you play. When you start a game whose save came from another computer, "
           "Lichii asks before using it, and if both saves changed it lets you choose which to "
           "keep. The save replaced is kept in the save_sync_backups folder. Saves follow the "
           "profile you play with on each computer."));
    grid->addWidget(save_sync_help, 13, 0, 1, 3);

    save_sync_folder_hint = new QLabel(save_sync_group);
    save_sync_folder_hint->setWordWrap(true);
    save_sync_folder_hint->setOpenExternalLinks(true);
    grid->addWidget(save_sync_folder_hint, 12, 0, 1, 3);
    grid->setColumnStretch(1, 1);

    ui->verticalLayout_3->addWidget(save_sync_group);

    connect(save_sync_enabled, &QCheckBox::toggled, this,
            &ConfigureFilesystem::UpdateSaveSyncControls);
    connect(save_sync_backend, &QComboBox::currentIndexChanged, this,
            &ConfigureFilesystem::UpdateSaveSyncControls);
    connect(save_sync_folder_button, &QToolButton::clicked, this, [this] {
        const auto folder = QFileDialog::getExistingDirectory(
            this, tr("Select Save Sync Folder..."), save_sync_folder->text());
        if (!folder.isEmpty()) {
            save_sync_folder->setText(folder);
        }
    });
    connect(google_sign_in, &QPushButton::clicked, this,
            &ConfigureFilesystem::OnGoogleSignInClicked);
    connect(save_sync_now, &QPushButton::clicked, this, &ConfigureFilesystem::OnSyncNowClicked);
    connect(webdav_test, &QPushButton::clicked, this, &ConfigureFilesystem::OnWebDavTestClicked);
    for (QLineEdit* edit : {webdav_url, webdav_user, webdav_password}) {
        connect(edit, &QLineEdit::textEdited, this, [this] {
            webdav_result.reset();
            UpdateSaveSyncControls();
        });
    }
    connect(&webdav_watcher, &QFutureWatcher<SaveSync::StoreResult>::finished, this, [this] {
        webdav_result = webdav_watcher.result();
        UpdateSaveSyncControls();
    });
    connect(&sync_now_watcher, &QFutureWatcher<SaveSync::Summary>::finished, this, [this] {
        UpdateLastSyncText();
        UpdateSaveSyncControls();
    });
    connect(&google_watcher, &QFutureWatcher<SaveSync::StoreResult>::finished, this, [this] {
        const auto result = google_watcher.result();
        google_sign_in_stop.reset();
        if (!result.ok) {
            QMessageBox::warning(this, tr("Google Drive"), QString::fromStdString(result.error));
        }
        UpdateSaveSyncControls();
    });
}

void ConfigureFilesystem::UpdateLastSyncText() {
    if (sync_now_watcher.isRunning()) {
        save_sync_badge->SetState(Spotlight::SyncBadge::State::Busy);
        save_sync_last->setText(tr("Syncing your saves..."));
        save_sync_last->setStyleSheet({});
        return;
    }
    const auto status = SaveSync::LastStatus();
    if (!status) {
        save_sync_badge->SetState(Spotlight::SyncBadge::State::Idle);
        save_sync_last->setText(tr("Last sync: not yet this session."));
        return;
    }
    save_sync_badge->SetState(status->failed ? Spotlight::SyncBadge::State::Problem
                                             : Spotlight::SyncBadge::State::Done);
    const auto when = QDateTime::fromMSecsSinceEpoch(status->time_ms).toString(
        QLocale().timeFormat(QLocale::ShortFormat));
    save_sync_last->setText(tr("Last sync (%1): %2")
                                .arg(when, QString::fromStdString(status->text)));
    save_sync_last->setStyleSheet(status->failed ? QStringLiteral("color: #d9534f;")
                                                 : QString{});
}

void ConfigureFilesystem::OnSyncNowClicked() {
    if (sync_now_watcher.isRunning()) {
        return;
    }
    // Sync with the save sync choices on screen, even before OK; other settings wait for OK.
    ApplySaveSyncSettings();
    const auto user = QtCommon::system->GetProfileManager().GetUser(
        static_cast<std::size_t>(Settings::values.current_user.GetValue()));
    std::string error;
    std::shared_ptr<SaveSync::Store> store = SaveSync::MakeConfiguredStore(error);
    if (!user || !store) {
        QMessageBox::information(this, tr("Save Sync"),
                                 user ? QString::fromStdString(error)
                                      : tr("Create a profile before syncing saves."));
        return;
    }
    sync_now_watcher.setFuture(QtConcurrent::run(
        [store, user = *user] { return SaveSync::SyncAll(*store, user); }));
    UpdateLastSyncText();
    UpdateSaveSyncControls();
}

void ConfigureFilesystem::UpdateSaveSyncControls() {
    const bool enabled = save_sync_enabled->isChecked();
    const auto backend = save_sync_backend->currentData().toString();
    const bool google = backend == QStringLiteral("google_drive");
    const bool lan = backend == QStringLiteral("lan");
    const bool folder = lan || backend == QStringLiteral("folder");
    const bool webdav = backend == QStringLiteral("webdav");
    const bool checking = webdav_watcher.isRunning();
    const bool busy = google_watcher.isRunning();

    save_sync_backend->setEnabled(enabled);
    save_sync_ask_upload->setEnabled(enabled);
    for (QWidget* widget : {static_cast<QWidget*>(save_sync_folder_label),
                            static_cast<QWidget*>(save_sync_folder),
                            static_cast<QWidget*>(save_sync_folder_button)}) {
        widget->setVisible(folder);
        widget->setEnabled(enabled);
    }
    save_sync_folder_hint->setVisible(folder);
    if (lan) {
        save_sync_folder->setPlaceholderText(tr("A folder Syncthing shares between your devices"));
        save_sync_folder_hint->setText(
            tr("Saves go straight from one computer to the other over your home network, "
               "without any cloud. Install the free app <a href=\"https://syncthing.net\">"
               "Syncthing</a> on each computer, share one folder between them, and choose that "
               "folder here on each computer. Saves copy across while both computers are on."));
    } else if (folder) {
        save_sync_folder->setPlaceholderText(
            tr("A folder in iCloud Drive, OneDrive or Dropbox"));
        save_sync_folder_hint->setText(
            tr("Choose a folder inside iCloud Drive, OneDrive or Dropbox on each computer. "
               "Their app uploads your saves, so the other computer can be off."));
    }
    for (QWidget* widget :
         {static_cast<QWidget*>(webdav_url_label), static_cast<QWidget*>(webdav_url),
          static_cast<QWidget*>(webdav_user_label), static_cast<QWidget*>(webdav_user),
          static_cast<QWidget*>(webdav_password_label), static_cast<QWidget*>(webdav_password),
          static_cast<QWidget*>(webdav_badge), static_cast<QWidget*>(webdav_status),
          static_cast<QWidget*>(webdav_test)}) {
        widget->setVisible(webdav);
        widget->setEnabled(enabled && !checking);
    }
    const auto url = webdav_url->text().trimmed();
    const bool has_password = SaveSync::WebDav::HasPassword(
        url.toStdString(), webdav_user->text().trimmed().toStdString());
    const bool unencrypted = url.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive);
    webdav_password->setPlaceholderText(has_password ? tr("Saved. Type a new one to replace it.")
                                                     : QString{});
    if (checking) {
        webdav_badge->SetState(Spotlight::SyncBadge::State::Busy);
        webdav_status->setText(tr("Connecting to the server..."));
    } else if (webdav_result && webdav_result->ok) {
        webdav_badge->SetState(Spotlight::SyncBadge::State::Done);
        webdav_status->setText(
            unencrypted ? tr("Connected, without encryption: fine on your home network only. "
                             "Use the same address and account on your other devices.")
                        : tr("Connected. Use the same address and account on your other "
                             "devices."));
    } else if (webdav_result) {
        webdav_badge->SetState(Spotlight::SyncBadge::State::Problem);
        webdav_status->setText(QString::fromStdString(webdav_result->error));
    } else {
        webdav_badge->SetState(Spotlight::SyncBadge::State::Idle);
        webdav_status->setText(
            url.isEmpty()  ? tr("Enter your server's WebDAV address. Nextcloud shows it under "
                                "Files > Settings > WebDAV.")
            : has_password ? tr("Password saved on this computer for this server.")
                           : tr("Enter the password, then check the connection."));
    }
    // A build with its own Google client needs nothing but the sign-in; the client fields only
    // show without one, or when a client was already entered (it overrides the built-in).
    const bool show_client = !SaveSync::GoogleDrive::HasBuiltInClient() ||
                             !google_client_id->text().trimmed().isEmpty() ||
                             !google_client_secret->text().trimmed().isEmpty();
    for (QWidget* widget : {static_cast<QWidget*>(google_client_id_label),
                            static_cast<QWidget*>(google_client_id),
                            static_cast<QWidget*>(google_client_secret_label),
                            static_cast<QWidget*>(google_client_secret)}) {
        widget->setVisible(google && show_client);
        widget->setEnabled(enabled && !busy);
    }
    for (QWidget* widget :
         {static_cast<QWidget*>(google_badge), static_cast<QWidget*>(google_status),
          static_cast<QWidget*>(google_sign_in)}) {
        widget->setVisible(google);
        widget->setEnabled(enabled && !busy);
    }
    save_sync_now->setEnabled(enabled && !busy && !checking && !sync_now_watcher.isRunning());
    UpdateLastSyncText();
    if (busy && google_sign_in_stop) {
        google_badge->SetState(Spotlight::SyncBadge::State::Busy);
        google_status->setText(tr("Waiting for Google... Finish signing in in your browser."));
        google_sign_in->setText(tr("Cancel"));
        google_sign_in->setEnabled(true);
    } else if (busy) {
        google_badge->SetState(Spotlight::SyncBadge::State::Busy);
        google_status->setText(tr("Signing out..."));
    } else if (SaveSync::GoogleDrive::IsSignedIn()) {
        google_badge->SetState(Spotlight::SyncBadge::State::Done);
        const auto email = SaveSync::GoogleDrive::AccountEmail();
        google_status->setText(email.empty()
                                   ? tr("Signed in to Google Drive.")
                                   : tr("Signed in to Google Drive as %1. Sign in with the same "
                                        "account on your other devices.")
                                         .arg(QString::fromStdString(email)));
        google_sign_in->setText(tr("Sign out"));
    } else {
        google_badge->SetState(Spotlight::SyncBadge::State::Idle);
        google_status->setText(tr("Not signed in."));
        google_sign_in->setText(tr("Sign in with Google"));
    }
}

void ConfigureFilesystem::OnGoogleSignInClicked() {
    if (google_watcher.isRunning()) {
        if (google_sign_in_stop) {
            google_sign_in_stop->request_stop();
        }
        return;
    }
    if (SaveSync::GoogleDrive::IsSignedIn()) {
        google_watcher.setFuture(QtConcurrent::run([] {
            SaveSync::GoogleDrive::SignOut();
            return SaveSync::StoreResult{};
        }));
        UpdateSaveSyncControls();
        return;
    }
    // An entered client overrides the built-in one, as at sync time.
    auto client_id = google_client_id->text().trimmed().toStdString();
    auto client_secret = google_client_secret->text().trimmed().toStdString();
    if ((client_id.empty() || client_secret.empty()) &&
        SaveSync::GoogleDrive::HasBuiltInClient()) {
        client_id = SaveSync::GoogleDrive::BuiltInClientId();
        client_secret = SaveSync::GoogleDrive::BuiltInClientSecret();
    }
    if (client_id.empty() || client_secret.empty()) {
        QMessageBox::information(
            this, tr("Google Drive"),
            tr("Enter the OAuth client ID and secret of a \"Desktop app\" client from your "
               "Google Cloud project first. The project needs the Google Drive API turned on."));
        return;
    }
    google_sign_in_stop.emplace();
    const auto open_url = [](const std::string& url) {
        // Called on the sign-in thread; the browser is opened from the UI thread.
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [url = QString::fromStdString(url)] {
                QDesktopServices::openUrl(QUrl::fromEncoded(url.toUtf8()));
            },
            Qt::QueuedConnection);
    };
    google_watcher.setFuture(
        QtConcurrent::run([client_id, client_secret, open_url,
                           stop = google_sign_in_stop->get_token()] {
            return SaveSync::GoogleDrive::SignIn(client_id, client_secret, open_url, stop);
        }));
    UpdateSaveSyncControls();
}

void ConfigureFilesystem::OnWebDavTestClicked() {
    if (webdav_watcher.isRunning()) {
        return;
    }
    // Store a typed password first, so the check and later syncs use the same one.
    ApplySaveSyncSettings();
    const auto url = webdav_url->text().trimmed().toStdString();
    const auto user = webdav_user->text().trimmed().toStdString();
    webdav_result.reset();
    webdav_watcher.setFuture(
        QtConcurrent::run([url, user] { return SaveSync::WebDav::TestConnection(url, user); }));
    UpdateSaveSyncControls();
}

void ConfigureFilesystem::SetDirectory(DirectoryTarget target, QLineEdit* edit) {
    QString caption;

    switch (target) {
    case DirectoryTarget::NAND:
        caption = tr("Select Emulated NAND Directory...");
        break;
    case DirectoryTarget::SD:
        caption = tr("Select Emulated SD Directory...");
        break;
    case DirectoryTarget::Save:
        caption = tr("Select Save Data Directory...");
        break;
    case DirectoryTarget::Gamecard:
        caption = tr("Select Gamecard Path...");
        break;
    case DirectoryTarget::Dump:
        caption = tr("Select Dump Directory...");
        break;
    case DirectoryTarget::Load:
        caption = tr("Select Mod Load Directory...");
        break;
    }

    QString str;
    if (target == DirectoryTarget::Gamecard) {
        str = QFileDialog::getOpenFileName(this, caption, QFileInfo(edit->text()).dir().path(),
                                           QStringLiteral("NX Gamecard;*.xci"));
    } else {
        str = QFileDialog::getExistingDirectory(this, caption, edit->text());
    }

    if (str.isNull() || str.isEmpty()) {
        return;
    }

    if (str.back() != QChar::fromLatin1('/')) {
        str.append(QChar::fromLatin1('/'));
    }

    edit->setText(str);
}

void ConfigureFilesystem::SetSaveDirectory() {
    const QString current_path = ui->save_directory_edit->text();
    const QString nand_path = ui->nand_directory_edit->text();

    QMessageBox msgBox(this);
    msgBox.setWindowTitle(tr("Save Data Directory"));
    msgBox.setText(tr("Choose an action for the save data directory:"));

    QPushButton* customButton = msgBox.addButton(tr("Set Custom Path"), QMessageBox::ActionRole);
    QPushButton* resetButton = msgBox.addButton(tr("Reset to NAND"), QMessageBox::ActionRole);
    msgBox.addButton(QMessageBox::Cancel);

    msgBox.exec();

    if (msgBox.clickedButton() == customButton) {
        QString new_path = QFileDialog::getExistingDirectory(
            this, tr("Select Save Data Directory..."), current_path);

        if (new_path.isNull() || new_path.isEmpty()) {
            return;
        }

        if (new_path.back() != QChar::fromLatin1('/')) {
            new_path.append(QChar::fromLatin1('/'));
        }

        if (new_path != current_path) {
            PromptSaveMigration(current_path, new_path);
            ui->save_directory_edit->setText(new_path);
        }
    } else if (msgBox.clickedButton() == resetButton) {
        if (current_path != nand_path) {
            PromptSaveMigration(current_path, nand_path);
            ui->save_directory_edit->setText(nand_path);
        }
    }
}

void ConfigureFilesystem::PromptSaveMigration(const QString& from_path, const QString& to_path) {
    namespace fs = std::filesystem;

    const fs::path source_save_dir = fs::path(from_path.toStdString()) / "user" / "save";
    const fs::path dest_save_dir = fs::path(to_path.toStdString()) / "user" / "save";

    std::error_code ec;

    bool source_has_saves = false;
    if (Common::FS::Exists(source_save_dir)) {
        bool source_empty = fs::is_empty(source_save_dir, ec);
        source_has_saves = !ec && !source_empty;
    }

    // Check if destination already has saves
    bool dest_has_saves = false;
    if (Common::FS::Exists(dest_save_dir)) {
        bool dest_empty = fs::is_empty(dest_save_dir, ec);
        dest_has_saves = !ec && !dest_empty;
    }

    if (!source_has_saves) {
        return;
    }

    QString message;
    if (dest_has_saves) {
        message = tr("Save data exists in both the old and new locations.\n\n"
                     "Old: %1\n"
                     "New: %2\n\n"
                     "Would you like to migrate saves from the old location?\n"
                     "WARNING: This will overwrite any conflicting saves in the new location!")
                      .arg(QString::fromStdString(source_save_dir.string()))
                      .arg(QString::fromStdString(dest_save_dir.string()));
    } else {
        message = tr("Would you like to migrate your save data to the new location?\n\n"
                     "From: %1\n"
                     "To: %2")
                      .arg(QString::fromStdString(source_save_dir.string()))
                      .arg(QString::fromStdString(dest_save_dir.string()));
    }

    QMessageBox::StandardButton reply =
        QMessageBox::question(this, tr("Migrate Save Data"), message,
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);

    if (reply != QMessageBox::Yes) {
        return;
    }

    QProgressDialog progress(tr("Migrating save data..."), tr("Cancel"), 0, 0, this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(0);
    progress.show();

    if (!Common::FS::Exists(dest_save_dir)) {
        if (!Common::FS::CreateDirs(dest_save_dir)) {
            progress.close();
            QMessageBox::warning(this, tr("Migration Failed"),
                                 tr("Failed to create destination directory."));
            return;
        }
    }

    fs::copy(source_save_dir, dest_save_dir,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);

    progress.close();

    if (ec) {
        QMessageBox::warning(
            this, tr("Migration Failed"),
            tr("Failed to migrate save data:\n%1").arg(QString::fromStdString(ec.message())));
        return;
    }

    QMessageBox::StandardButton deleteReply =
        QMessageBox::question(this, tr("Migration Complete"),
                              tr("Save data has been migrated successfully.\n\n"
                                 "Would you like to delete the old save data?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No);

    if (deleteReply == QMessageBox::Yes) {
        Common::FS::RemoveDirRecursively(source_save_dir);
    }
}

void ConfigureFilesystem::ResetMetadata() {
    QtCommon::Game::ResetMetadata();
}

void ConfigureFilesystem::UpdateEnabledControls() {
    ui->gamecard_current_game->setEnabled(ui->gamecard_inserted->isChecked());
    ui->gamecard_path_edit->setEnabled(ui->gamecard_inserted->isChecked() &&
                                       !ui->gamecard_current_game->isChecked());
    ui->gamecard_path_button->setEnabled(ui->gamecard_inserted->isChecked() &&
                                         !ui->gamecard_current_game->isChecked());
}

void ConfigureFilesystem::RetranslateUI() {
    ui->retranslateUi(this);
}
