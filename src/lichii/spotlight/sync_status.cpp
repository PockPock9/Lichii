// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/sync_status.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

#include <QEvent>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPropertyAnimation>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariantAnimation>

#include "lichii/spotlight/theme.h"

namespace Spotlight {

namespace {

constexpr int CardWidth = 340;
constexpr int ShadowMargin = 14;

/// A cloud in the unit square, scaled into r.
QPainterPath CloudPath(const QRectF& r) {
    const auto at = [&](qreal x, qreal y) {
        return QPointF{r.left() + x * r.width(), r.top() + y * r.height()};
    };
    const auto circle = [&](qreal x, qreal y, qreal radius) {
        QPainterPath path;
        path.addEllipse(at(x, y), radius * r.width(), radius * r.height());
        return path;
    };
    QPainterPath base;
    base.addRoundedRect(QRectF{at(0.16, 0.50), at(0.86, 0.76)}, 0.13 * r.width(),
                        0.13 * r.height());
    return base.united(circle(0.33, 0.56, 0.17))
        .united(circle(0.53, 0.44, 0.23))
        .united(circle(0.72, 0.58, 0.15));
}

/// Draws the first `amount` (0 to 1) of the polyline through points.
void DrawPartialLine(QPainter& painter, const std::vector<QPointF>& points, qreal amount) {
    qreal total = 0;
    for (std::size_t i = 1; i < points.size(); ++i) {
        total += QLineF{points[i - 1], points[i]}.length();
    }
    qreal left = total * std::clamp(amount, 0.0, 1.0);
    QPainterPath path{points.front()};
    for (std::size_t i = 1; i < points.size() && left > 0; ++i) {
        const QLineF segment{points[i - 1], points[i]};
        if (segment.length() <= left) {
            path.lineTo(points[i]);
            left -= segment.length();
        } else {
            path.lineTo(segment.pointAt(left / segment.length()));
            left = 0;
        }
    }
    painter.drawPath(path);
}

void PaintCardBackground(QPainter& painter, const QRectF& card) {
    // A soft shadow: a few rounded rects growing outwards, each fainter.
    for (int i = 1; i <= 4; ++i) {
        QColor shadow = Color::Shadow();
        shadow.setAlpha(shadow.alpha() / (i * 3));
        painter.setPen(Qt::NoPen);
        painter.setBrush(shadow);
        painter.drawRoundedRect(card.adjusted(-i * 2, -i * 2 + 3, i * 2, i * 2 + 3),
                                Radius::Panel + i * 2, Radius::Panel + i * 2);
    }
    painter.setBrush(Color::DialogSolid());
    painter.setPen(QPen(Color::StrokeSubtle(), 1));
    painter.drawRoundedRect(card.adjusted(0.5, 0.5, -0.5, -0.5), Radius::Panel, Radius::Panel);
}

} // namespace

// ---------------------------------------------------------------------------------------------

SyncBadge::SyncBadge(int size, QWidget* parent)
    : QWidget(parent), spin(new QVariantAnimation(this)), reveal(new QVariantAnimation(this)) {
    setFixedSize(size, size);
    setAttribute(Qt::WA_TranslucentBackground);
    spin->setStartValue(0.0);
    spin->setEndValue(360.0);
    spin->setDuration(900);
    spin->setLoopCount(-1);
    connect(spin, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        angle = value.toReal();
        update();
    });
    reveal->setStartValue(0.0);
    reveal->setEndValue(1.0);
    reveal->setDuration(520);
    reveal->setEasingCurve(QEasingCurve::OutCubic);
    connect(reveal, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        progress = value.toReal();
        update();
    });
}

void SyncBadge::SetState(State new_state) {
    if (new_state == state) {
        return;
    }
    state = new_state;
    if (state == State::Busy) {
        reveal->stop();
        spin->start();
    } else {
        spin->stop();
        progress = 0;
        reveal->start();
    }
    update();
}

void SyncBadge::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const qreal size = width();
    const qreal stroke = std::max(2.0, size / 14.0);
    const QRectF ring = QRectF{rect()}.adjusted(stroke, stroke, -stroke, -stroke);

    QColor tone = Color::Accent();
    if (state == State::Done) {
        tone = Color::Success();
    } else if (state == State::Problem) {
        tone = Color::Warning();
    }

    // The disc behind the glyph.
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::WithAlpha(tone, 0x24));
    painter.drawEllipse(ring);

    // The ring: a spinning arc while busy, filling up once done.
    painter.setBrush(Qt::NoBrush);
    if (state == State::Busy) {
        painter.setPen(QPen(Color::Stroke(), stroke));
        painter.drawEllipse(ring);
        painter.setPen(QPen(tone, stroke, Qt::SolidLine, Qt::RoundCap));
        painter.drawArc(ring, static_cast<int>((90 - angle) * 16), -110 * 16);
    } else if (state != State::Idle) {
        painter.setPen(QPen(tone, stroke, Qt::SolidLine, Qt::RoundCap));
        painter.drawArc(ring, 90 * 16, static_cast<int>(-360 * 16 * progress));
    }

    const QRectF inner = ring.adjusted(size * 0.2, size * 0.2, -size * 0.2, -size * 0.2);
    const auto at = [&](qreal x, qreal y) {
        return QPointF{inner.left() + x * inner.width(), inner.top() + y * inner.height()};
    };
    switch (state) {
    case State::Idle:
    case State::Busy: {
        // The cloud bobs gently while busy.
        const qreal bob =
            state == State::Busy ? std::sin(angle * std::numbers::pi / 180.0) * size * 0.025 : 0.0;
        painter.setPen(Qt::NoPen);
        painter.setBrush(tone);
        painter.drawPath(CloudPath(inner.translated(0, bob)));
        break;
    }
    case State::Done:
        painter.setPen(QPen(tone, stroke * 1.15, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        DrawPartialLine(painter, {at(0.14, 0.52), at(0.40, 0.76), at(0.88, 0.26)},
                        std::min(1.0, progress * 1.25));
        break;
    case State::Problem:
        painter.setPen(QPen(tone, stroke * 1.15, Qt::SolidLine, Qt::RoundCap));
        painter.drawLine(at(0.5, 0.14), at(0.5, 0.14 + 0.46 * std::min(1.0, progress * 1.4)));
        if (progress > 0.6) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(tone);
            painter.drawEllipse(at(0.5, 0.84), stroke * 0.7, stroke * 0.7);
        }
        break;
    }
}

// ---------------------------------------------------------------------------------------------

SyncCard::SyncCard(QWidget* parent)
    : QWidget(parent), badge(new SyncBadge(40, this)), title(new QLabel(this)),
      detail(new QLabel(this)) {
    setAttribute(Qt::WA_TranslucentBackground);
    // Titles and details can hold game and device names: never interpret them as markup.
    title->setTextFormat(Qt::PlainText);
    detail->setTextFormat(Qt::PlainText);
    title->setFont(Font(14, 600));
    detail->setFont(Font(12));
    detail->setWordWrap(true);
    title->setWordWrap(true);
    title->setStyleSheet(QStringLiteral("color: %1; background: transparent;")
                             .arg(CssColor(Color::Text())));
    detail->setStyleSheet(QStringLiteral("color: %1; background: transparent;")
                              .arg(CssColor(Color::TextSecondary())));

    auto* text = new QVBoxLayout;
    text->setSpacing(2);
    text->addStretch();
    text->addWidget(title);
    text->addWidget(detail);
    text->addStretch();
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(16, 14, 18, 14);
    row->setSpacing(14);
    row->addWidget(badge, 0, Qt::AlignVCenter);
    row->addLayout(text, 1);
    setFixedWidth(CardWidth);
}

void SyncCard::Set(SyncBadge::State state, const QString& title_text,
                   const QString& detail_text) {
    badge->SetState(state);
    title->setText(title_text);
    detail->setText(detail_text);
    detail->setVisible(!detail_text.isEmpty());
    // adjustSize measures the labels unwrapped; long game names wrap at the card's width.
    layout()->activate();
    resize(CardWidth, std::max(layout()->totalHeightForWidth(CardWidth), sizeHint().height()));
}

void SyncCard::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(Color::StrokeSubtle(), 1));
    painter.setBrush(Color::DialogSolid());
    painter.drawRoundedRect(QRectF{rect()}.adjusted(0.5, 0.5, -0.5, -0.5), Radius::Panel,
                            Radius::Panel);
}

// ---------------------------------------------------------------------------------------------

SyncToast::SyncToast(QWidget* anchor_)
    : QWidget(anchor_, Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus),
      anchor(anchor_), card(new SyncCard(this)), fade(new QPropertyAnimation(this, "windowOpacity",
                                                                             this)),
      hold(new QTimer(this)) {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    card->move(ShadowMargin, ShadowMargin);
    hold->setSingleShot(true);
    connect(hold, &QTimer::timeout, this, [this] {
        fade->stop();
        fade->setDuration(420);
        fade->setStartValue(windowOpacity());
        fade->setEndValue(0.0);
        fade->start();
    });
    connect(fade, &QPropertyAnimation::finished, this, [this] {
        if (windowOpacity() <= 0.01) {
            hide();
        }
    });
    anchor->installEventFilter(this);
}

void SyncToast::Show(SyncBadge::State state, const QString& title, const QString& detail) {
    hold->stop();
    card->Set(state, title, detail);
    FadeIn();
}

void SyncToast::Finish(SyncBadge::State state, const QString& title, const QString& detail,
                       int hold_ms) {
    card->Set(state, title, detail);
    FadeIn();
    hold->start(hold_ms);
}

void SyncToast::FadeIn() {
    resize(card->width() + ShadowMargin * 2, card->height() + ShadowMargin * 2);
    Place();
    if (!isVisible() || windowOpacity() < 1.0) {
        if (!isVisible()) {
            setWindowOpacity(0.0);
            show();
        }
        fade->stop();
        fade->setDuration(220);
        fade->setStartValue(windowOpacity());
        fade->setEndValue(1.0);
        fade->start();
    }
    raise();
}

void SyncToast::Place() {
    // The anchor's bottom-right corner, or the screen's when the anchor is hidden or minimised.
    QRect area;
    if (anchor->isVisible() && !anchor->isMinimized()) {
        area = QRect{anchor->mapToGlobal(QPoint{}), anchor->size()};
    } else if (const QScreen* screen = anchor->screen() ? anchor->screen()
                                                       : QGuiApplication::primaryScreen()) {
        area = screen->availableGeometry();
    }
    move(area.right() - width() - 8, area.bottom() - height() - 8);
}

void SyncToast::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    PaintCardBackground(painter, QRectF{card->geometry()});
}

bool SyncToast::eventFilter(QObject* watched, QEvent* event) {
    if (isVisible() && (event->type() == QEvent::Move || event->type() == QEvent::Resize ||
                        event->type() == QEvent::WindowStateChange)) {
        Place();
    }
    return QWidget::eventFilter(watched, event);
}

// ---------------------------------------------------------------------------------------------

SyncOverlay::SyncOverlay(QWidget* window_, int delay_ms)
    : QWidget(window_, Qt::Tool | Qt::FramelessWindowHint), window(window_),
      card(new SyncCard(this)) {
    setAttribute(Qt::WA_TranslucentBackground);
    setWindowModality(Qt::ApplicationModal);
    setCursor(Qt::BusyCursor);
    window->installEventFilter(this);
    QTimer::singleShot(delay_ms, this, [this] {
        if (window->isVisible()) {
            shown = true;
            Follow();
            show();
            raise();
        }
    });
}

void SyncOverlay::Set(SyncBadge::State state, const QString& title, const QString& detail) {
    card->Set(state, title, detail);
    Follow();
}

void SyncOverlay::Follow() {
    setGeometry(QRect{window->mapToGlobal(QPoint{}), window->size()});
    card->move((width() - card->width()) / 2, (height() - card->height()) / 2);
}

bool SyncOverlay::eventFilter(QObject* watched, QEvent* event) {
    if (isVisible() && (event->type() == QEvent::Move || event->type() == QEvent::Resize)) {
        Follow();
    }
    return QWidget::eventFilter(watched, event);
}

void SyncOverlay::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.fillRect(rect(), Color::WithAlpha(Color::DialogScrim(), IsLight() ? 0x70 : 0xa8));
    PaintCardBackground(painter, QRectF{card->geometry()});
}

} // namespace Spotlight
