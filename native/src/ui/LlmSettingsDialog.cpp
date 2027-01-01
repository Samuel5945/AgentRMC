#include "ui/LlmSettingsDialog.h"

#include "core/ThemeManager.h"
#include "core/LlmClient.h"
#include "core/Profiles.h"
#include "core/VoiceSettings.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>

LlmSettingsDialog::LlmSettingsDialog(ProfileStore *store, QWidget *parent, bool embedded)
    : QDialog(parent), store_(store) {
    const bool emb = embedded;
    setObjectName(emb ? QStringLiteral("voiceTabPage")
                      : QStringLiteral("voiceDialog"));
    if (emb) {
        setWindowFlags(Qt::Widget);
    } else {
        setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
        setAttribute(Qt::WA_TranslucentBackground, false);
        setFixedWidth(460);
    }

    const QJsonObject llmApi =
        store_->voiceConfig().value("llm_api").toObject();

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(emb ? 0 : 18, emb ? 0 : 16,
                             emb ? 0 : 18, emb ? 0 : 16);
    root->setSpacing(emb ? 8 : 10);

    if (!emb) {
        auto *head = new QHBoxLayout;
        auto *title = new QLabel(QString::fromUtf8("桌宠对话（LLM）"));
        title->setObjectName("captureTitle");
        auto *close = new QPushButton(QString::fromUtf8("✕"));
        close->setObjectName("ghostText");
        close->setCursor(Qt::PointingHandCursor);
        close->setFixedWidth(24);
        connect(close, &QPushButton::clicked, this, &QDialog::reject);
        head->addWidget(title);
        head->addStretch(1);
        head->addWidget(close);
        root->addLayout(head);
    }

    const auto addRow = [root](const QString &labelText, QWidget *field) {
        auto *row = new QHBoxLayout;
        auto *label = new QLabel(labelText);
        label->setObjectName("muted");
        label->setFixedWidth(98);
        row->addWidget(label);
        row->addWidget(field, 1);
        root->addLayout(row);
    };

    baseUrl_ = new QLineEdit(llmApi.value("base_url").toString());
    baseUrl_->setPlaceholderText(
        QString::fromUtf8("留空 = 用语音反馈（TTS）的 Base URL"));
    baseUrl_->setToolTip(QString::fromUtf8(
        "OpenAI 兼容根地址（/chat/completions 会被自动拼在后面）。"));
    addRow(QString::fromUtf8("Base URL"), baseUrl_);

    apiKey_ = new QLineEdit(llmApi.value("api_key").toString());
    apiKey_->setEchoMode(QLineEdit::Password);
    apiKey_->setPlaceholderText(
        QString::fromUtf8("留空 = 用语音反馈（TTS）的 API Key"));
    apiKey_->setToolTip(QString::fromUtf8(
        "只保存在本机 config.json。不同平台才需要单独填。"));
    addRow(QString::fromUtf8("API Key"), apiKey_);

    model_ = new QComboBox;
    model_->setEditable(true);
    model_->addItem(QStringLiteral("mimo-v2.6-flash"));
    model_->addItem(QStringLiteral("mimo-v2.6-pro"));
    model_->addItem(QStringLiteral("gpt-4o-mini"));
    model_->addItem(QStringLiteral("deepseek-chat"));
    model_->setCurrentText(llmApi.value("model").toString());
    if (model_->currentText().isEmpty()) {
        model_->setCurrentText(QStringLiteral("mimo-v2.6-flash"));
    }
    model_->setToolTip(QString::fromUtf8(
        "对话用的模型，必填。对话闭环要快，建议 flash/mini 档。"));
    addRow(QString::fromUtf8("模型"), model_);

    system_ = new QLineEdit(llmApi.value("system").toString());
    system_->setPlaceholderText(QString::fromUtf8(
        "人设/风格指令；留空用内置默认（口语化、两句话以内）"));
    addRow(QString::fromUtf8("人设"), system_);

    // MiMo 平台免费注册入口（对话模型 mimo-v2.6-flash 就在这个平台）。
    // MiMo 平台免费注册入口：TTS/云端 ASR/对话模型都能用免费额度。
    auto *mimoReg = new QPushButton(QString::fromUtf8("免费注册小米 MiMo（有免费额度）"));
    mimoReg->setObjectName("guideLink");
    mimoReg->setCursor(Qt::PointingHandCursor);
    connect(mimoReg, &QPushButton::clicked, this, [] {
        QDesktopServices::openUrl(QUrl(QStringLiteral("https://platform.xiaomimimo.com?ref=5JPFPY")));
    });
    addRow(QString::fromUtf8("没有 Key？"), mimoReg);

    // 回复音色：对话模式的朗读可独立于「语音反馈」选音色；空 = 跟随。
    chatVoice_ = new QComboBox;
    chatVoice_->setEditable(true);
    chatVoice_->addItem(QStringLiteral("Chloe"));
    const QJsonObject ttsObj = store_->voiceConfig().value("tts").toObject();
    chatVoice_->setCurrentText(ttsObj.value("chat_voice").toString().trimmed());
    if (chatVoice_->lineEdit() != nullptr) {
        chatVoice_->lineEdit()->setPlaceholderText(
            QString::fromUtf8("留空 = 跟随语音反馈的音色"));
    }
    chatVoice_->setToolTip(QString::fromUtf8(
        "对话模式朗读回复用的音色\n"
        "留空 = 跟随「语音播报」页里的音色\n"
        "换 TTS 平台/模型后记得换成它支持的音色名"));
    addRow(QString::fromUtf8("回复音色"), chatVoice_);

    auto *testRow = new QHBoxLayout;
    test_ = new QPushButton(QString::fromUtf8("测试"));
    test_->setObjectName("ghostSmall");
    test_->setCursor(Qt::PointingHandCursor);
    connect(test_, &QPushButton::clicked, this, &LlmSettingsDialog::test);
    testRow->addWidget(test_);
    testRow->addStretch(1);
    root->addLayout(testRow);

    note_ = new QLabel(QString::fromUtf8(
        "右键桌宠开「对话模式」后：说话 → 转写 → 模型回答 → TTS 念出来，"
        "回复不再粘贴到输入框。对话开关在语音主界面「对话」按钮和桌宠右键，"
        "桌宠收起后回复仍会用语音给出（文字落语音面板/事件流）。"));
    note_->setObjectName("dialogNote");
    note_->setWordWrap(true);
    root->addWidget(note_);
    note_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    note_->setMinimumHeight(note_->fontMetrics().lineSpacing() * 3 + 6);
    if (emb) {
        root->addStretch(1);
    }

    if (!emb) {
        auto *foot = new QHBoxLayout;
        auto *cancel = new QPushButton(QString::fromUtf8("取消"));
        cancel->setObjectName("ghostSmall");
        cancel->setCursor(Qt::PointingHandCursor);
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        auto *save = new QPushButton(QString::fromUtf8("保存"));
        save->setObjectName("primary");
        save->setCursor(Qt::PointingHandCursor);
        save->setFixedWidth(86);
        connect(save, &QPushButton::clicked, this, &LlmSettingsDialog::save);
        foot->addStretch(1);
        foot->addWidget(cancel);
        foot->addWidget(save);
        root->addLayout(foot);
    }

    llm_ = new LlmClient(this);
    connect(llm_, &LlmClient::replied, this, [this](const QString &text, qint64) {
        test_->setEnabled(true);
        QString preview = text;
        if (preview.size() > 80) {
            preview = preview.left(80) + QString::fromUtf8("…");
        }
        note_->setStyleSheet(QStringLiteral("color:%1;").arg(ThemeManager::instance().css(QStringLiteral("ok"))));
        note_->setText(QString::fromUtf8("✓ 模型回复：%1").arg(preview));
    });
    connect(llm_, &LlmClient::failed, this, [this](const QString &error, qint64) {
        test_->setEnabled(true);
        note_->setStyleSheet(QStringLiteral("color:%1;").arg(ThemeManager::instance().css(QStringLiteral("danger"))));
        note_->setText(QString::fromUtf8("测试失败：%1").arg(error));
    });
}

void LlmSettingsDialog::test() {
    // 和真实对话同一条回退链：Key/Base URL 留空 = 沿用语音反馈（TTS）的，
    // 不然 TTS 那边填了 Key、这里留空时点测试会误报「还差配置」。
    QString baseUrl = baseUrl_->text().trimmed();
    QString apiKey = apiKey_->text().trimmed();
    if (baseUrl.isEmpty() || apiKey.isEmpty()) {
        const VoiceOptions opts = resolveVoiceOptions(
            store_->config(), QJsonObject{},
            QCoreApplication::applicationDirPath());
        if (baseUrl.isEmpty()) {
            baseUrl = opts.llmApiBaseUrl;
        }
        if (apiKey.isEmpty()) {
            apiKey = opts.llmApiKey;
        }
    }
    llm_->setOptions(baseUrl, apiKey, model_->currentText(),
                     system_->text());
    if (!llm_->ready()) {
        note_->setStyleSheet(QStringLiteral("color:%1;").arg(ThemeManager::instance().css(QStringLiteral("warn"))));
        note_->setText(QString::fromUtf8(
            "还差配置：模型必填，Key 可以留空沿用语音反馈的。"));
        return;
    }
    test_->setEnabled(false);
    note_->setStyleSheet(QString());
    note_->setText(QString::fromUtf8("问模型中…（几秒）"));
    QJsonArray messages{
        QJsonObject{{"role", "system"}, {"content", system_->text().trimmed().isEmpty()
                                                     ? QString::fromUtf8("你是语音桌宠，用中文口语简短回答。")
                                                     : system_->text()}},
        QJsonObject{{"role", "user"}, {"content", QString::fromUtf8("用一句话打个招呼")}}};
    llm_->chat(messages);
}

bool LlmSettingsDialog::commitSave() {
    // llm_api 对象整体读改写：updateVoice 是浅合并。
    QJsonObject patch = store_->voiceConfig().value("llm_api").toObject();
    patch["base_url"] = baseUrl_->text().trimmed();
    patch["api_key"] = apiKey_->text().trimmed();
    patch["model"] = model_->currentText().trimmed();
    const QString persona = system_->text().trimmed();
    if (persona.isEmpty()) {
        patch.remove("system");
    } else {
        patch["system"] = persona;
    }
    if (!store_->updateVoice(QJsonObject{{"llm_api", patch}})) {
        note_->setText(QString::fromUtf8("保存失败：无法写入 config.json"));
        note_->setStyleSheet(QStringLiteral("color:%1;").arg(ThemeManager::instance().css(QStringLiteral("danger"))));
        return false;
    }
    // 回复音色存在 voice.tts 里（TTS 合成配置一处管），空 = 删掉跟随全局。
    QJsonObject tts = store_->voiceConfig().value("tts").toObject();
    const QString chatVoice = chatVoice_->currentText().trimmed();
    if (chatVoice.isEmpty()) {
        tts.remove("chat_voice");
    } else {
        tts["chat_voice"] = chatVoice;
    }
    if (!store_->updateVoice(QJsonObject{{"tts", tts}})) {
        note_->setText(QString::fromUtf8("保存失败：无法写入 config.json"));
        note_->setStyleSheet(QStringLiteral("color:%1;").arg(ThemeManager::instance().css(QStringLiteral("danger"))));
        return false;
    }
    return true;
}

void LlmSettingsDialog::save() {
    if (commitSave()) {
        emit saved();
        accept();
    }
}

QString LlmSettingsDialog::modelValue() const {
    return model_->currentText().trimmed();
}
