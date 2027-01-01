#pragma once

#include <QDialog>

class AsrSettingsDialog;
class LlmSettingsDialog;
class TtsSettingsDialog;
class ProfileStore;
class QCheckBox;
class QComboBox;
class QDragEnterEvent;
class QDropEvent;
class QLabel;
class QPushButton;
class QTabWidget;
class QWidget;

// 模型与语音设置：识别 ASR / 对话 LLM / 语音播报 / 通用 四个页签共用一个外层
// 「保存」一次写入并立即生效；子设置面板以 embedded 模式内嵌，不再层层弹窗。
class VoiceSettingsDialog final : public QDialog {
    Q_OBJECT

public:
    explicit VoiceSettingsDialog(ProfileStore *store, QWidget *parent = nullptr);

signals:
    void saved();
    // 保留兼容信号（旧版子对话框即时保存用；现统一由 saved 一次生效）。
    void optionsApplied();

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    QWidget *buildAsrTab();
    QWidget *buildGeneralTab();
    void save();
    void refreshStatus();
    void showPageNote();
    void fitNote();
    void failOn(int tabIndex, const QString &text);
    // 让小白只挑一个模型包：解压、找模型目录、装到程序自己的 models\ 下。
    void importModel(bool senseVoice);
    void importFromPath(const QString &file, const QString &expectedBackend);
    // 拖入的主题包仍可装好启用（主题切换在主界面「主题」弹窗里）。
    void importThemeFrom(const QString &file);

    ProfileStore *store_ = nullptr;
    QString senseDefault_;
    QString qwenDefault_;
    QTabWidget *tabs_ = nullptr;
    AsrSettingsDialog *asrPage_ = nullptr;
    LlmSettingsDialog *llmPage_ = nullptr;
    TtsSettingsDialog *ttsPage_ = nullptr;
    QWidget *asrTab_ = nullptr;
    QComboBox *backend_ = nullptr;
    QComboBox *language_ = nullptr;
    QComboBox *kbHotkey_ = nullptr;
    QLabel *senseState_ = nullptr;
    QLabel *qwenState_ = nullptr;
    QPushButton *senseImport_ = nullptr;
    QPushButton *qwenImport_ = nullptr;
    QLabel *note_ = nullptr;
    QCheckBox *paste_ = nullptr;
    QCheckBox *autoEnter_ = nullptr;
    QCheckBox *headset_ = nullptr;
    QLabel *mediaHint_ = nullptr;
};
