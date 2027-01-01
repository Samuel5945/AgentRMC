#include "WaveformButton.h"

#include "core/ThemeManager.h"

#include <QDateTime>
#include <QFontMetrics>
#include <QPainter>
#include <QtMath>

namespace {

QColor token(const QString &name, const QColor &fallback) {
    const QColor color = ThemeManager::instance().color(name);
    return color.isValid() ? color : fallback;
}

}  // namespace

void paintWaveBars(QPainter &painter, const QRectF &area, double level,
                   bool active, const QColor &color) {
    const qreal t = QDateTime::currentMSecsSinceEpoch() / 1000.0;
    const int n = qMax(12, int(area.width() / 7));
    const qreal bw = area.width() / (2.0 * n - 1);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    for (int i = 0; i < n; ++i) {
        qreal h;
        if (active) {
            h = (0.25 + 0.75 * qBound(0.0, level, 1.0)) *
                (0.35 + 0.65 * qAbs(qSin(t * 9 + i * 0.55)));
            h = qMax<qreal>(h, 0.08);
        } else {
            // 静态声波轮廓：中间高两端低的包络 + 每根条的细小起伏。
            const qreal x = i / qreal(n - 1);
            const qreal env = qSin(x * 3.141592653589793);
            h = 0.18 + 0.72 * env * env * (0.75 + 0.25 * qSin(i * 0.9));
        }
        const qreal bh = h * area.height();
        painter.drawRoundedRect(
            QRectF(area.left() + i * 2 * bw, area.center().y() - bh / 2, bw, bh),
            bw / 2, bw / 2);
    }
}

WaveformButton::WaveformButton(QWidget *parent) : QPushButton(parent) {
    setObjectName("voiceKey");
    setFixedHeight(40);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setAccessibleName(QString::fromUtf8("语音键"));
}

void WaveformButton::setListening(bool on) {
    if (listening_ == on) {
        return;
    }
    listening_ = on;
    update();
}

void WaveformButton::setRecording(bool on) {
    if (recording_ == on) {
        return;
    }
    recording_ = on;
    update();
}

void WaveformButton::setLevel(double level) {
    level_ = qBound(0.0, level, 1.0);
    if (recording_) {
        update();
    }
}

void WaveformButton::paintEvent(QPaintEvent *event) {
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF box = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    QColor bars;
    QColor bg;
    QColor edge;
    if (recording_) {
        bars = QColor(0x3f, 0xb9, 0x50);
        bg = QColor(63, 185, 80, 26);
        edge = QColor(63, 185, 80, 90);
    } else if (listening_) {
        bars = token(QStringLiteral("accent"), QColor(79, 140, 255));
        bg = token(QStringLiteral("w8"), QColor(255, 255, 255, 8));
        edge = token(QStringLiteral("w14"), QColor(255, 255, 255, 14));
    } else {
        bars = token(QStringLiteral("faint"), QColor(0x46, 0x50, 0x5e));
        bg = token(QStringLiteral("w6"), QColor(255, 255, 255, 6));
        edge = token(QStringLiteral("w10"), QColor(255, 255, 255, 10));
    }
    painter.setPen(QPen(edge, 1));
    painter.setBrush(bg);
    painter.drawRoundedRect(box, 10, 10);

    const QString fullText = recording_
                                ? QString::fromUtf8("录音中 · 再点结束")
                                : (listening_ ? QString::fromUtf8("点击说话")
                                              : QString::fromUtf8("未开启监听"));
    const QString shortText = recording_
                                 ? QString::fromUtf8("录音中")
                                 : (listening_ ? QString::fromUtf8("说话")
                                               : QString::fromUtf8("未监听"));
    QFont f = font();
    f.setPixelSize(qBound(10, int(box.height() * 0.21), 14));
    f.setWeight(QFont::DemiBold);
    const QFontMetrics fm(f);

    const qreal padL = qMax<qreal>(14.0, box.height() * 0.26);
    const qreal iconH = qBound(15.0, box.height() * 0.38, 24.0);
    const qreal iconW = iconH * 0.72;
    const qreal textX = box.left() + padL + iconW + 9.0;
    const qreal barsRight = box.right() - padL;
    QString label = box.width() >= 250.0 ? fullText : shortText;
    qreal textW = fm.horizontalAdvance(label);
    qreal barsLeft = textX + textW + 14.0;
    if (barsRight - barsLeft < 48.0 && label != shortText) {
        label = shortText;
        textW = fm.horizontalAdvance(label);
        barsLeft = textX + textW + 10.0;
    }

    // 麦克风图标：胶囊麦头 + 下半圆托弧（180°→360° 在 Qt Y 向下坐标系走底半圆）+ 立杆底座。
    const qreal cx = box.left() + padL + iconW / 2.0;
    const qreal iconTop = box.center().y() - iconH * 0.45;
    const qreal headW = iconH * 0.44;
    const qreal headH = iconH * 0.56;
    painter.setPen(Qt::NoPen);
    painter.setBrush(bars);
    painter.drawRoundedRect(QRectF(cx - headW / 2.0, iconTop, headW, headH),
                            headW / 2.0, headW / 2.0);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(bars, qMax<qreal>(1.4, iconH * 0.085), Qt::SolidLine,
                        Qt::RoundCap, Qt::RoundJoin));
    painter.drawArc(QRectF(cx - iconH * 0.33, iconTop + iconH * 0.14,
                           iconH * 0.66, iconH * 0.56),
                    180 * 16, 180 * 16);
    painter.drawLine(QPointF(cx, iconTop + iconH * 0.70),
                     QPointF(cx, iconTop + iconH * 0.88));
    painter.drawLine(QPointF(cx - iconH * 0.22, iconTop + iconH * 0.88),
                     QPointF(cx + iconH * 0.22, iconTop + iconH * 0.88));

    painter.setFont(f);
    painter.setPen(token(QStringLiteral("text"), QColor(0xe6, 0xec, 0xf5)));
    painter.drawText(QRectF(textX, box.top(), textW + 4.0, box.height()),
                     Qt::AlignLeft | Qt::AlignVCenter, label);

    if (barsRight - barsLeft >= 48.0) {
        painter.setPen(Qt::NoPen);
        paintWaveBars(painter,
                      QRectF(barsLeft, box.top() + box.height() * 0.22,
                             barsRight - barsLeft, box.height() * 0.56),
                      level_, recording_, bars);
    }
}
