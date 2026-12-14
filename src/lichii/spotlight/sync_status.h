// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

class QLabel;
class QPropertyAnimation;
class QTimer;
class QVariantAnimation;

namespace Spotlight {

/// Save sync's icon: a cloud in a ring that spins while busy. Done fills the ring and draws a
/// check in; Problem shows an exclamation mark.
class SyncBadge final : public QWidget {
    Q_OBJECT
public:
    enum class State { Idle, Busy, Done, Problem };

    explicit SyncBadge(int size, QWidget* parent = nullptr);

    void SetState(State state);
    State GetState() const {
        return state;
    }

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    State state = State::Idle;
    QVariantAnimation* spin;
    QVariantAnimation* reveal;
    qreal angle = 0;
    qreal progress = 1;
};

/// A rounded card with the badge, a title and a detail line.
class SyncCard final : public QWidget {
    Q_OBJECT
public:
    explicit SyncCard(QWidget* parent = nullptr);

    void Set(SyncBadge::State state, const QString& title, const QString& detail = {});

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    SyncBadge* badge;
    QLabel* title;
    QLabel* detail;
};

/// A card in the bottom-right corner of a window that shows a sync as it runs and its result,
/// then fades away. It never takes focus, so it can't interrupt a game or typing.
class SyncToast final : public QWidget {
    Q_OBJECT
public:
    explicit SyncToast(QWidget* anchor);

    /// Shows the card and keeps it up (a sync still running).
    void Show(SyncBadge::State state, const QString& title, const QString& detail = {});
    /// Shows the card, then fades it out after hold_ms.
    void Finish(SyncBadge::State state, const QString& title, const QString& detail = {},
                int hold_ms = 3200);

protected:
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void Place();
    void FadeIn();

    QWidget* anchor;
    SyncCard* card;
    QPropertyAnimation* fade;
    QTimer* hold;
};

/// Dims a window and shows a card over it while a sync must finish before going on, such as
/// before a game opens its save. Blocks input to the application while shown. It appears only
/// after a short delay, so a quick sync never flashes it.
class SyncOverlay final : public QWidget {
    Q_OBJECT
public:
    explicit SyncOverlay(QWidget* window, int delay_ms = 300);

    void Set(SyncBadge::State state, const QString& title, const QString& detail = {});
    /// True once the overlay has appeared.
    bool WasShown() const {
        return shown;
    }

protected:
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void Follow();

    QWidget* window;
    SyncCard* card;
    bool shown = false;
};

} // namespace Spotlight
