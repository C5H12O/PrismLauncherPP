/// SPDX-License-Identifier: GPL-3.0-only
#include "IdmProgressBar.h"

#include <QPainter>
#include <QTimer>
#include <algorithm>

namespace {
constexpr int kMinCellWidth = 10;
constexpr int kCellGap = 2;
constexpr int kCellRadius = 2;
}  // namespace

IdmProgressBar::IdmProgressBar(QWidget* parent) : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    m_timer = new QTimer(this);
    m_timer->setInterval(80);
    connect(m_timer, &QTimer::timeout, this, [this] {
        m_phase = (m_phase + 1) % 48;
        update();
    });
}

void IdmProgressBar::setProgress(qreal fraction)
{
    fraction = std::clamp(fraction, 0.0, 1.0);
    if (qFuzzyCompare(fraction + 1.0, m_fraction + 1.0)) {
        return;
    }
    m_fraction = fraction;
    update();
}

void IdmProgressBar::setIndeterminate(bool indeterminate)
{
    if (m_indeterminate == indeterminate) {
        return;
    }
    m_indeterminate = indeterminate;
    if (m_indeterminate) {
        m_timer->start();
    } else {
        m_timer->stop();
    }
    update();
}

QSize IdmProgressBar::sizeHint() const
{
    return { 200, 18 };
}

QSize IdmProgressBar::minimumSizeHint() const
{
    return { 80, 12 };
}

void IdmProgressBar::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    const qreal height = this->height();
    const int cellCount = std::max(1, (width() + kCellGap) / (kMinCellWidth + kCellGap));
    const qreal cellWidth = (width() - kCellGap * (cellCount - 1)) / qreal(cellCount);

    QColor background = palette().color(QPalette::Mid);
    background.setAlpha(90);
    const QColor fill = palette().color(QPalette::Highlight);

    painter.setPen(Qt::NoPen);
    for (int i = 0; i < cellCount; i++) {
        const QRectF cell(i * (cellWidth + kCellGap), 0, cellWidth, height);

        painter.setBrush(background);
        painter.drawRoundedRect(cell, kCellRadius, kCellRadius);

        qreal cellFill = 0.0;
        if (m_indeterminate) {
            // 一段循环移动的高亮窗口
            const int center = (m_phase % 24) * cellCount / 24;
            const int distance = std::abs(i - center);
            if (distance < 3) {
                cellFill = 1.0 - distance / 3.0;
            }
        } else {
            cellFill = std::clamp(m_fraction * cellCount - i, 0.0, 1.0);
        }

        if (cellFill > 0.0) {
            QColor color = fill;
            color.setAlphaF(m_indeterminate ? cellFill : 1.0);
            painter.setBrush(color);
            painter.drawRoundedRect(QRectF(cell.left(), cell.top(), cell.width() * cellFill, height), kCellRadius,
                                    kCellRadius);
        }
    }

    painter.setPen(palette().color(QPalette::Text));
    QFont textFont = font();
    textFont.setPointSizeF(std::max(7.0, textFont.pointSizeF() - 1.0));
    painter.setFont(textFont);
    const QString label = m_indeterminate ? QStringLiteral("...") : QStringLiteral("%1%").arg(int(m_fraction * 100));
    painter.drawText(rect(), Qt::AlignCenter, label);
}
