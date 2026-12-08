/// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QWidget>

class QTimer;

// IDM 风格的多格进度条：把进度画成若干小格，按比例填充
class IdmProgressBar : public QWidget {
    Q_OBJECT

   public:
    explicit IdmProgressBar(QWidget* parent = nullptr);

    // fraction 取值 0.0 ~ 1.0
    void setProgress(qreal fraction);
    void setIndeterminate(bool indeterminate);

    [[nodiscard]] QSize sizeHint() const override;
    [[nodiscard]] QSize minimumSizeHint() const override;

   protected:
    void paintEvent(QPaintEvent* event) override;

   private:
    qreal m_fraction = 0.0;
    bool m_indeterminate = false;
    int m_phase = 0;
    QTimer* m_timer = nullptr;
};
