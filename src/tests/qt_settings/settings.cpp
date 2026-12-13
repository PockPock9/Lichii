// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTest>
#include "common/settings.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_page.h"

namespace {

QAbstractButton* FindButton(QWidget& parent, const QString& text) {
    for (auto* button : parent.findChildren<QAbstractButton*>()) {
        if (button->isVisible() && (button->text() == text || button->accessibleName() == text)) {
            return button;
        }
    }
    return nullptr;
}

class SettingsTests final : public QObject {
    Q_OBJECT

private slots:
    void PresetsAndInheritance() {
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto& values = Settings::values;
        auto* fps = builder.BuildWidget(&values.fps_limit, apply);
        auto* scale = builder.BuildWidget(&values.resolution_setup, apply);
        QVERIFY(fps && scale);
        Spotlight::SettingsPage page(nullptr, true);
        const int quick = page.AddQuickCategory();
        Spotlight::AddQuickSettings(&page, quick, &source, &source, &source, false, [] {}, [] {});
        page.SetCategory(quick);
        page.show();
        auto* twice = FindButton(page, QStringLiteral("2×"));
        auto* sixty = FindButton(page, QStringLiteral("60"));
        auto* custom = FindButton(page, QStringLiteral("Custom"));
        QVERIFY(twice && sixty && custom);
        twice->click();
        sixty->click();
        QCOMPARE(scale->combobox->currentData().toUInt(),
                 static_cast<u32>(Settings::ResolutionSetup::Res2X));
        QCOMPARE(fps->spinbox->value(), 60);
        custom->click();
        auto* dialog = page.findChild<QDialog*>();
        QVERIFY(dialog);
        auto* edit = dialog->findChild<QLineEdit*>();
        auto* accept = FindButton(*dialog, QStringLiteral("Apply"));
        QVERIFY(edit && accept);
        edit->setText(QStringLiteral("481"));
        accept->click();
        QVERIFY(dialog->isVisible());
        QCOMPARE(fps->spinbox->value(), 60);
        edit->setText(QStringLiteral("90"));
        accept->click();
        QCOMPARE(fps->spinbox->value(), 90);
        for (const auto& save : apply) {
            save(false);
        }
        QCOMPARE(values.fps_limit.GetValue(), 90U);
        QCOMPARE(values.resolution_setup.GetValue(), Settings::ResolutionSetup::Res2X);
        QCOMPARE(values.fps_limit.GetValue(true), 0U);
        for (auto* reset : page.findChildren<QAbstractButton*>(QStringLiteral("overrideReset"))) {
            reset->click();
        }
        for (const auto& save : apply) {
            save(false);
        }
        QVERIFY(values.fps_limit.UsingGlobal());
        QVERIFY(values.resolution_setup.UsingGlobal());
        Settings::SetConfiguringGlobal(true);
    }

    void UnlimitedSpeedInheritance() {
        auto& values = Settings::values;
        const auto limited = values.use_speed_limit.GetValue(true);
        values.use_speed_limit.SetValue(false);
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* speed = builder.BuildWidget(&values.speed_limit, apply);
        QVERIFY(speed && speed->checkbox && speed->spinbox);
        auto* control = Spotlight::SettingsPage::BindSetting(speed);
        control->setParent(&source);
        const auto* status = control->findChild<QLabel*>(QStringLiteral("overrideStatus"));
        QVERIFY(status);
        QCOMPARE(status->text(), QStringLiteral("Global · Unlimited"));
        speed->checkbox->click();
        QCOMPARE(status->text(), QStringLiteral("Changed · Global: Unlimited"));
        Settings::SetConfiguringGlobal(true);
        values.use_speed_limit.SetValue(limited);
    }

    void AliasDestinations() {
        Spotlight::SettingsPage page(nullptr, false);
        const int quick = page.AddQuickCategory();
        const int graphics =
            page.AddCategory(QStringLiteral("Graphics"), {}, QStringLiteral("monitor"), Qt::yellow);
        const auto shader_key = QStringLiteral("use_asynchronous_shaders");
        const auto skip_key = QStringLiteral("skip_cpu_inner_invalidation");
        const auto present_key = QStringLiteral("async_presentation");
        page.SetAdvancedSections(
            graphics, {{{}, {}, {shader_key, skip_key}, QStringLiteral("Advanced graphics")},
                       {{}, {}, {present_key}, QStringLiteral("Vulkan")}});
        auto* shader = new QCheckBox;
        auto* invalidation = new QCheckBox;
        auto* presentation = new QCheckBox;
        page.AddAdvancedRow(graphics, shader_key, QStringLiteral("Shader"), {}, shader);
        page.AddAdvancedRow(graphics, skip_key, QStringLiteral("Invalidation"), {}, invalidation);
        page.AddAdvancedRow(graphics, present_key, QStringLiteral("Presentation"), {},
                            presentation);
        page.SetCategory(quick);
        page.show();
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search);
        search->setText(QStringLiteral("async"));
        QVERIFY(shader->isVisible() && presentation->isVisible());
        QVERIFY(!invalidation->isVisible());
        search->setText(QStringLiteral("skip CPU inner validation"));
        QVERIFY(!shader->isVisible() && !presentation->isVisible());
        QVERIFY(invalidation->isVisible());
        auto* link =
            FindButton(page, QStringLiteral("Show Invalidation in Graphics › Advanced graphics"));
        QVERIFY(link);
        link->click();
        QVERIFY(search->text().isEmpty());
        QVERIFY(invalidation->isVisible() && shader->isVisible());
        QVERIFY(!presentation->isVisible());
    }
};

} // namespace

QTEST_MAIN(SettingsTests)
#include "settings.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
