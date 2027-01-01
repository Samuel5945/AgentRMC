#pragma once

#include <QPushButton>

class QPainter;

// 声波条：idle 静态波形，active 时随电平+时间相位跳动。
// 语音键与语音主界面麦克风内盘共用这一种图形语言。
void paintWaveBars(QPainter &painter, const QRectF &area, double level,
                   bool active, const QColor &color);

// 语音键：左侧麦克风图标 + 状态短文案（未开启监听 / 点击说话 / 录音中 · 再点结束），
// 右侧声波条随电平跳动；录音绿 / 待命主题色 / 未监听灰，全走主题令牌。
class WaveformButton final : public QPushButton {
    Q_OBJECT

public:
    explicit WaveformButton(QWidget *parent = nullptr);

    void setListening(bool on);
    void setRecording(bool on);
    void setLevel(double level);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    bool listening_ = false;
    bool recording_ = false;
    double level_ = 0.0;
};
