#include "VoiceSettingsDialog.h"

#include "core/ModelImport.h"
#include "core/Profiles.h"
#include "core/SystemControl.h"
#include "core/ThemeManager.h"
#include "core/VoiceSettings.h"
#include "ui/AsrSettingsDialog.h"
#include "ui/LlmSettingsDialog.h"
#include "ui/ToggleSwitch.h"
#include "ui/TtsSettingsDialog.h"

#include <QAbstractButton>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QIcon>
#include <QImage>
#include <QLabel>
#include <QPixmap>
#include <QPushButton>
#include <QStandardPaths>
#include <QTabBar>
#include <QTabWidget>
#include <QWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace {

// 状态字色走主题 token：浅色模式要压深，硬编码的深色盘值在白底只有 2~3:1。
void tintStatus(QLabel *label, const char *token) {
    if (label == nullptr) {
        return;
    }
    label->setStyleSheet(
        QStringLiteral("color:%1;")
            .arg(ThemeManager::instance().css(QString::fromLatin1(token))));
}

}  // namespace

VoiceSettingsDialog::VoiceSettingsDialog(ProfileStore *store, QWidget *parent)
    : QDialog(parent), store_(store) {
    setObjectName("voiceDialog");
    setWindowTitle(QString::fromUtf8("模型与语音设置"));
    setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, false);
    setFixedWidth(500);
    setAcceptDrops(true);
    // 主题包素材可能被覆盖过：重扫一次，供 TTS「跟随形象」音色占位与主题导入使用。
    ThemeManager::instance().refreshFromDisk();

    const VoiceOptions defaults = resolveVoiceOptions(
        store_->config(), QJsonObject{},
        QCoreApplication::applicationDirPath());
    senseDefault_ = defaults.senseVoiceDir;
    qwenDefault_ = defaults.qwen3Dir;

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(18, 14, 18, 14);
    root->setSpacing(8);

    auto *head = new QHBoxLayout;
    auto *title = new QLabel(QString::fromUtf8("模型与语音设置"));
    title->setObjectName("captureTitle");
    auto *close = new QPushButton(QString::fromUtf8("✕"));
    close->setObjectName("ghostText");
    close->setCursor(Qt::PointingHandCursor);
    close->setFixedWidth(24);
    close->setToolTip(QString::fromUtf8("关闭（不保存未提交的修改）"));
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    head->addWidget(title);
    head->addStretch(1);
    head->addWidget(close);
    root->addLayout(head);

    tabs_ = new QTabWidget;
    tabs_->setObjectName("modelTabs");
    tabs_->setDocumentMode(true);
    // 内嵌子面板自身边距为 0，统一套这层 (12,10,12,6) 容器：四页左缘和首行完全对齐。
    const auto wrapTab = [](QWidget *inner) {
        auto *box = new QWidget;
        box->setObjectName(QStringLiteral("voiceTabPage"));
        auto *lay = new QVBoxLayout(box);
        lay->setContentsMargins(12, 10, 12, 6);
        lay->setSpacing(0);
        lay->addWidget(inner);
        return box;
    };
    asrTab_ = buildAsrTab();
    tabs_->addTab(asrTab_, QString::fromUtf8("识别 ASR"));
    llmPage_ = new LlmSettingsDialog(store_, nullptr, true);
    tabs_->addTab(wrapTab(llmPage_), QString::fromUtf8("对话 LLM"));
    ttsPage_ = new TtsSettingsDialog(store_, nullptr, true);
    tabs_->addTab(wrapTab(ttsPage_), QString::fromUtf8("语音播报"));
    tabs_->addTab(buildGeneralTab(), QString::fromUtf8("通用"));
    root->addWidget(tabs_, 1);

    note_ = new QLabel;
    note_->setObjectName("dialogNote");
    note_->setWordWrap(true);
    root->addWidget(note_);

    auto *foot = new QHBoxLayout;
    auto *cancel = new QPushButton(QString::fromUtf8("取消"));
    cancel->setObjectName("ghostSmall");
    cancel->setCursor(Qt::PointingHandCursor);
    cancel->setToolTip(QString::fromUtf8("放弃四页未保存的修改（已即存的系统控制开关除外）"));
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    auto *save = new QPushButton(QString::fromUtf8("保存"));
    save->setObjectName("primary");
    save->setCursor(Qt::PointingHandCursor);
    save->setFixedWidth(96);
    save->setToolTip(QString::fromUtf8("一次保存四个页签里的全部修改并立即生效"));
    connect(save, &QPushButton::clicked, this, &VoiceSettingsDialog::save);
    foot->addStretch(1);
    foot->addWidget(cancel);
    foot->addWidget(save);
    root->addLayout(foot);

    connect(tabs_, &QTabWidget::currentChanged, this,
            [this](int) { refreshStatus(); });
    connect(backend_, &QComboBox::currentIndexChanged, this,
            [this] { refreshStatus(); });
    for (QAbstractButton *button : findChildren<QAbstractButton *>()) {
        if (button->objectName() != QStringLiteral("qt_tabwidget_tabbar")) {
            button->setFocusPolicy(Qt::NoFocus);
        }
    }
    refreshStatus();

    // QTabWidget::sizeHint 只按当前页算：直接按首屏高度固定会把更高的页挤掉底排。
    // 开弹窗时先按最高的一页给 QTabWidget 定最小高度并 adjustSize，之后切页高度恒定。
    int maxPageH = 0;
    for (int i = 0; i < tabs_->count(); ++i) {
        tabs_->setCurrentIndex(i);
        QWidget *w = tabs_->currentWidget();
        if (w != nullptr && w->layout() != nullptr) {
            w->layout()->activate();
        }
        maxPageH = qMax(maxPageH, w != nullptr ? w->sizeHint().height() : 0);
    }
    tabs_->setCurrentIndex(0);
    tabs_->setMinimumHeight(maxPageH + tabs_->tabBar()->sizeHint().height() + 24);
    adjustSize();
}

QWidget *VoiceSettingsDialog::buildAsrTab() {
    auto *page = new QWidget;
    page->setObjectName("voiceTabPage");
    auto *asrLay = new QVBoxLayout(page);
    asrLay->setContentsMargins(12, 10, 12, 6);
    asrLay->setSpacing(8);

    const QJsonObject voice = store_->voiceConfig();
    auto *backendRow = new QHBoxLayout;
    auto *backendLabel = new QLabel(QString::fromUtf8("识别方式"));
    backendLabel->setObjectName("muted");
    backendLabel->setFixedWidth(98);
    backend_ = new QComboBox;
    backend_->addItem(QString::fromUtf8("转发当前应用热键（推荐 · 0 模型）"), "hotkey");
    backend_->addItem(QString::fromUtf8("本地 SenseVoice（离线 · 需导入模型）"),
                      "sensevoice");
    backend_->addItem(QString::fromUtf8("本地 Qwen3-ASR（离线 · 模型约 1GB）"), "qwen3");
    backend_->addItem(QString::fromUtf8("云端 ASR（在线模型 · 需配置 Key）"), "api");
    QString backendKey = voice.value("backend").toString();
    if (backendKey.isEmpty()) {
        backendKey = voice.value("mode").toString() == QStringLiteral("local")
                         ? QStringLiteral("sensevoice")
                         : QStringLiteral("hotkey");
    }
    const int index = backend_->findData(backendKey);
    backend_->setCurrentIndex(index >= 0 ? index : 0);
    backendRow->addWidget(backendLabel);
    backendRow->addWidget(backend_, 1);
    asrLay->addLayout(backendRow);

    auto *langRow = new QHBoxLayout;
    auto *langLabel = new QLabel(QString::fromUtf8("识别语言"));
    langLabel->setObjectName("muted");
    langLabel->setFixedWidth(98);
    language_ = new QComboBox;
    language_->addItem(QString::fromUtf8("自动 · 中英混合（推荐）"), "auto");
    language_->addItem(QString::fromUtf8("中文"), "zh");
    language_->addItem(QString::fromUtf8("English"), "en");
    language_->addItem(QString::fromUtf8("日本語"), "ja");
    language_->addItem(QString::fromUtf8("한국어"), "ko");
    language_->addItem(QString::fromUtf8("粤语"), "yue");
    QString languageKey = voice.value("asr_language").toString().trimmed().toLower();
    if (languageKey.isEmpty()) {
        languageKey = QStringLiteral("auto");
    }
    const int langIndex = language_->findData(languageKey);
    language_->setCurrentIndex(langIndex >= 0 ? langIndex : 0);
    language_->setToolTip(QString::fromUtf8(
        "只对 SenseVoice 生效\n"
        "说「打开 WorkBuddy」这类中英混的话选自动\n"
        "英文应用名不会被硬翻成汉字"));
    langRow->addWidget(langLabel);
    langRow->addWidget(language_, 1);
    asrLay->addLayout(langRow);

    auto addModelRow = [&](const QString &labelText, QLabel **state,
                           QPushButton **import) {
        auto *line = new QHBoxLayout;
        auto *label = new QLabel(labelText);
        label->setObjectName("muted");
        label->setFixedWidth(98);
        *state = new QLabel;
        (*state)->setObjectName("muted");
        *import = new QPushButton(QString::fromUtf8("导入模型包…"));
        (*import)->setObjectName("ghostSmall");
        (*import)->setCursor(Qt::PointingHandCursor);
        line->addWidget(label);
        line->addWidget(*state, 1);
        line->addWidget(*import);
        asrLay->addLayout(line);
    };

    addModelRow(QString::fromUtf8("SenseVoice"), &senseState_, &senseImport_);
    addModelRow(QString::fromUtf8("Qwen3-ASR"), &qwenState_, &qwenImport_);
    connect(senseImport_, &QPushButton::clicked, this,
            [this] { importModel(true); });
    connect(qwenImport_, &QPushButton::clicked, this,
            [this] { importModel(false); });


    auto *cloudHead = new QLabel(QString::fromUtf8("云端 ASR 参数（选「云端 ASR」识别方式时生效）"));
    cloudHead->setObjectName("sectionLabel");
    asrLay->addWidget(cloudHead);

    asrPage_ = new AsrSettingsDialog(store_, page, true);
    asrLay->addWidget(asrPage_);
    return page;
}

QWidget *VoiceSettingsDialog::buildGeneralTab() {
    auto *page = new QWidget;
    page->setObjectName("voiceTabPage");
    auto *genLay = new QVBoxLayout(page);
    genLay->setContentsMargins(12, 10, 12, 8);
    genLay->setSpacing(8);

    const QJsonObject voice = store_->voiceConfig();
    const VoiceOptions defaults = resolveVoiceOptions(
        store_->config(), QJsonObject{},
        QCoreApplication::applicationDirPath());

    auto *inHead = new QLabel(QString::fromUtf8("热键与输入"));
    inHead->setObjectName("sectionLabel");
    genLay->addWidget(inHead);

    // 无遥控器的全局键盘热键：一键开始/结束说话。
    auto *kbRow = new QHBoxLayout;
    auto *kbLabel = new QLabel(QString::fromUtf8("键盘热键"));
    kbLabel->setObjectName("muted");
    kbLabel->setFixedWidth(98);
    kbHotkey_ = new QComboBox;
    kbHotkey_->addItem(QString::fromUtf8("关闭"), "off");
    kbHotkey_->addItem(QString::fromUtf8("Ctrl+Alt+V"), "ctrl+alt+86");
    kbHotkey_->addItem(QString::fromUtf8("Ctrl+Alt+B"), "ctrl+alt+66");
    kbHotkey_->addItem(QString::fromUtf8("Ctrl+Shift+Space"), "ctrl+shift+32");
    kbHotkey_->addItem(QString::fromUtf8("Alt+V"), "alt+86");
    kbHotkey_->setToolTip(QString::fromUtf8(
        "不插遥控器也能用：全局一键开始/结束说话，静音后自动收尾\n"
        "组合键被别的程序占用时会注册失败，换一个即可"));
    const QJsonObject kb = voice.value("keyboard_hotkey").toObject();
    if (!kb.value("enabled").toBool(true)) {
        kbHotkey_->setCurrentIndex(0);
    } else {
        QStringList mods;
        for (const QJsonValue &value : kb.value("mods").toArray()) {
            mods.append(value.toString().toLower());
        }
        const QString key = QString("%1+%2")
                                .arg(mods.join(QLatin1Char('+')))
                                .arg(int(kb.value("vk").toDouble(0x56)));
        const int kbIndex = kbHotkey_->findData(key);
        kbHotkey_->setCurrentIndex(kbIndex >= 0 ? kbIndex : 1);
    }
    kbRow->addWidget(kbLabel);
    kbRow->addWidget(kbHotkey_, 1);
    genLay->addLayout(kbRow);

    paste_ = new QCheckBox(QString::fromUtf8("转写后粘贴到前台窗口"));
    paste_->setChecked(voice.value("paste").toBool(true));
    autoEnter_ = new QCheckBox(QString::fromUtf8("粘贴后自动回车"));
    autoEnter_->setChecked(voice.value("auto_enter").toBool(false));
    genLay->addWidget(paste_);
    genLay->addWidget(autoEnter_);

    const QJsonObject media = store_->config().value("media_voice").toObject();
    headset_ = new QCheckBox(QString::fromUtf8("耳机播放键 = 语音开关"));
    headset_->setChecked(media.value("enabled").toBool(true));
    headset_->setToolTip(QString::fromUtf8(
        "按一次开始、再按一次结束\n"
        "本地转写时静音 %1 秒自动收尾\n"
        "转发热键模式 %2 秒自动释放组合键，免得 Ctrl+Shift 一直按住")
        .arg(defaults.mediaSilenceMs / 1000)
        .arg(defaults.mediaAutoStopMs / 1000));
    genLay->addWidget(headset_);

    QStringList explicitScope;
    for (const QJsonValue &value : media.value("swallow_in").toArray()) {
        explicitScope << value.toString().toLower();
    }
    QStringList scope;
    for (const Profile &profile : store_->profiles()) {
        const bool hit = explicitScope.isEmpty()
                             ? !profile.voice.isEmpty()
                             : explicitScope.contains(profile.name.toLower());
        if (hit) {
            scope << profile.name;
        }
    }
    mediaHint_ = new QLabel(scope.isEmpty()
        ? QString::fromUtf8("当前没有场景配语音，耳机播放键保持系统媒体键；"
                            "在映射页给场景配上语音热键后会自动接管。")
        : QString::fromUtf8("只在 %1 场景接管，其余场景仍是系统媒体键。")
              .arg(scope.join(QStringLiteral(" / "))));
    mediaHint_->setObjectName("muted");
    mediaHint_->setWordWrap(true);
    genLay->addWidget(mediaHint_);

    mediaHint_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    mediaHint_->setMinimumHeight(mediaHint_->fontMetrics().lineSpacing() * 2 + 2);

    auto *sysHead = new QLabel(QString::fromUtf8("语音系统控制"));
    sysHead->setObjectName("sectionLabel");
    sysHead->setToolTip(QString::fromUtf8("总开关在应用页；这里只决定哪几类话允许就地执行（即改即存）"));
    genLay->addWidget(sysHead);
    // 语音系统控制的分类开关：总开关在应用页，这里只决定哪几类话允许就地执行。
    // 即改即存（和主题下拉一样），执行前每条命令现读，不用等保存。
    auto *systemRow = new QHBoxLayout;
    systemRow->setSpacing(6);
    auto *systemLabel = new QLabel(QString::fromUtf8("系统控制"));
    systemLabel->setObjectName("muted");
    systemLabel->setFixedWidth(98);
    systemLabel->setToolTip(QString::fromUtf8(
        "允许语音直接执行哪几类系统命令\n"
        "总开关「语音系统控制」在应用页；关掉的类会照原样听写下去"));
    systemRow->addWidget(systemLabel);
    const QStringList systemCategories = {QStringLiteral("volume"),
                                          QStringLiteral("brightness"),
                                          QStringLiteral("media"),
                                          QStringLiteral("power")};
    for (const QString &category : systemCategories) {
        const QString name = SystemControlSettings::categoryLabel(category);
        const QString key = QStringLiteral("voice_system_") + category;
        const QString tip = category == QStringLiteral("power")
                                ? QString::fromUtf8(
                                      "关屏幕、锁屏、睡眠、休眠、关机、重启\n"
                                      "睡眠/休眠/关机/重启还要再说「确认关机」这样的口令才执行")
                                : QString::fromUtf8("允许语音直接调%1").arg(name);
        auto *label = new QLabel(name);
        label->setObjectName("muted");
        label->setToolTip(tip);
        auto *toggle = new ToggleSwitch(store_->uiBool(key, true));
        toggle->setToolTip(tip);
        connect(toggle, &ToggleSwitch::toggled, this, [this, key](bool on) {
            store_->setUiBool(key, on);
        });
        systemRow->addWidget(label);
        systemRow->addWidget(toggle, 0, Qt::AlignVCenter);
        systemRow->addSpacing(4);
    }
    systemRow->addStretch(1);
    genLay->addLayout(systemRow);

    genLay->addStretch(1);
    return page;
}

void VoiceSettingsDialog::fitNote() {
    if (note_ == nullptr) {
        return;
    }
    note_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    note_->setMinimumHeight(0);
    const QRect br = note_->fontMetrics().boundingRect(
        QRect(0, 0, 440, 2000), Qt::TextWordWrap, note_->text());
    note_->setMinimumHeight(br.height() + 4);
}

void VoiceSettingsDialog::showPageNote() {
    if (tabs_ == nullptr || note_ == nullptr) {
        return;
    }
    note_->setStyleSheet(QString());
    const int tab = tabs_->currentIndex();
    if (tab == 1) {
        note_->setText(QString::fromUtf8(
            "Base URL / Key 留空会沿用「语音播报」页的配置；「测试」直接用本页当前填的内容。"));
    } else if (tab == 2) {
        note_->setText(QString::fromUtf8(
            "「试听」不保存也能试当前页音色；播报开关与参数点底部「保存」后生效。"));
    } else if (tab == 3) {
        note_->setText(QString::fromUtf8(
            "「系统控制」分类开关即改即存；热键、粘贴与耳机播放键点「保存」生效。"));
    } else {
        const QString backend = backend_->currentData().toString();
        if (backend == QStringLiteral("sensevoice")) {
            note_->setText(QString::fromUtf8(
                "本地离线识别，中英混合自带标点；未装模型先点上方「导入模型包…」，保存后生效。"));
        } else if (backend == QStringLiteral("qwen3")) {
            note_->setText(QString::fromUtf8(
                "本地大模型，52 种语言/22 种方言；模型包约 880MB 需先导入，保存后生效。"));
        } else if (backend == QLatin1String("api")) {
            note_->setText(QString::fromUtf8(
                "云端识别会把音频发到所填平台转写，本机不留存；改完点底部「保存」生效。"));
        } else {
            note_->setText(QString::fromUtf8(
                "不装模型，把语音键转成当前前台应用的热键（profiles.json 里配 voice.hotkey）。"));
        }
    }
    fitNote();
}

void VoiceSettingsDialog::refreshStatus() {
    auto state = [](QLabel *label, const QString &dir, bool sense) {
        if (label == nullptr) {
            return;
        }
        const bool ready = sense ? senseVoiceReady(dir, nullptr, nullptr)
                                 : qwen3Ready(dir, nullptr, nullptr, nullptr, nullptr);
        label->setText(ready ? QString::fromUtf8("✓ 已安装")
                             : QString::fromUtf8("未安装"));
        tintStatus(label, ready ? "ok" : "warn");
    };
    state(senseState_, senseDefault_, true);
    state(qwenState_, qwenDefault_, false);
    showPageNote();
}

void VoiceSettingsDialog::failOn(int tabIndex, const QString &text) {
    if (tabIndex >= 0 && tabs_ != nullptr) {
        tabs_->setCurrentIndex(tabIndex);
    }
    tintStatus(note_, "danger");
    note_->setText(text);
    fitNote();
}

void VoiceSettingsDialog::importModel(bool senseVoice) {
    // 用系统文件对话框：Qt 自绘的那种会继承深色主题的浅灰字，落在白底上看不清。
    const QString file = QFileDialog::getOpenFileName(
        this, QString::fromUtf8("选择模型包"),
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation),
        QString::fromUtf8("模型包 (*.zip *.tar.bz2 *.tbz2 *.tar.gz *.tgz)"));
    if (file.isEmpty()) {
        return;
    }
    importFromPath(file, senseVoice ? QStringLiteral("sensevoice")
                                    : QStringLiteral("qwen3"));
}

void VoiceSettingsDialog::importFromPath(const QString &file,
                                         const QString &expectedBackend) {
    const ModelImportResult result = importModelPackage(this, file);
    refreshStatus();
    note_->setStyleSheet(QString());
    if (!result.ok) {
        tintStatus(note_, "danger");
        note_->setText(result.error);
        fitNote();
        return;
    }
    const QString name = result.backend == QStringLiteral("qwen3")
                             ? QStringLiteral("Qwen3-ASR")
                             : QStringLiteral("SenseVoice");
    if (!expectedBackend.isEmpty() && expectedBackend != result.backend) {
        tintStatus(note_, "warn");
        note_->setText(QString::fromUtf8(
                           "装的是 %1 模型，可在「识别 ASR」页顶部「识别方式」里切过去。")
                           .arg(name));
        fitNote();
        return;
    }
    tabs_->setCurrentIndex(0);
    tintStatus(note_, "ok");
    note_->setText(
        QString::fromUtf8("%1 模型已装好，保存后生效。").arg(name));
    fitNote();
}

void VoiceSettingsDialog::dragEnterEvent(QDragEnterEvent *event) {
    if (modelPackageFromMime(event->mimeData()).isEmpty()) {
        event->ignore();
        return;
    }
    event->acceptProposedAction();
}

void VoiceSettingsDialog::dropEvent(QDropEvent *event) {
    const QString file = modelPackageFromMime(event->mimeData());
    if (file.isEmpty()) {
        event->ignore();
        return;
    }
    event->acceptProposedAction();
    // 主题包也是 zip，先认主题再走模型导入；认不出来才当模型包。
    if (ThemeManager::isThemePackage(file)) {
        importThemeFrom(file);
        return;
    }
    importFromPath(file, QString());
}

void VoiceSettingsDialog::importThemeFrom(const QString &file) {
    QString error;
    QStringList warnings;
    const QString id =
        ThemeManager::instance().importThemePackage(file, &error, &warnings);
    if (id.isEmpty()) {
        tintStatus(note_, "danger");
        note_->setText(QString::fromUtf8("导入失败：%1").arg(error));
        fitNote();
        return;
    }
    ThemeManager::instance().setTheme(id);
    tintStatus(note_, "ok");
    QString text = QString::fromUtf8("主题包已导入并启用（主题列表在主界面「主题」里切换）。");
    if (!warnings.isEmpty()) {
        text += QString::fromUtf8(" 提醒：%1")
                    .arg(warnings.mid(0, 2).join(QStringLiteral("；")) +
                         (warnings.size() > 2 ? QStringLiteral("…")
                                             : QString()));
    }
    note_->setText(text);
    fitNote();
}

void VoiceSettingsDialog::save() {
    const QString backend = backend_->currentData().toString();
    // 先全部预校验再写盘：任何一项不过都不落半个配置。
    if (backend == QStringLiteral("qwen3") ||
        backend == QStringLiteral("sensevoice")) {
        const bool ready =
            backend == QStringLiteral("qwen3")
                ? qwen3Ready(qwenDefault_, nullptr, nullptr, nullptr, nullptr)
                : senseVoiceReady(senseDefault_, nullptr, nullptr);
        if (!ready) {
            failOn(0, QString::fromUtf8(
                       "所选本地模型还没导入：先点「导入模型包…」，或把识别方式改回转发。"));
            return;
        }
    } else if (backend == QStringLiteral("api")) {
        const QString model = asrPage_->modelValue();
        QString key = asrPage_->apiKeyValue();
        if (key.isEmpty()) {
            key = resolveVoiceOptions(
                      store_->config(), QJsonObject{},
                      QCoreApplication::applicationDirPath()).asrApiKey;
        }
        if (model.isEmpty() || key.isEmpty()) {
            failOn(0, QString::fromUtf8(
                       "云端 ASR 缺模型或 Key：请在上方「云端 ASR 参数」填好模型和 API Key。"));
            return;
        }
    }
    if (llmPage_->modelValue().isEmpty()) {
        failOn(1, QString::fromUtf8(
                            "对话模型名不能为空：请在「对话 LLM」页填模型名再保存。"));
        return;
    }

    // 子页各自从 store 现读整体再改（asr_api / llm_api / tts 互不丢字段）。
    // 顺序 asr → llm → tts：tts 最后现读 tts 对象，正好保住 llm 刚写入的 chat_voice。
    if (!asrPage_->commitSave()) {
        failOn(0, QString::fromUtf8("云端 ASR 参数写入失败：请重试。"));
        return;
    }
    if (!llmPage_->commitSave()) {
        failOn(1, QString::fromUtf8("对话模型配置写入失败：请重试。"));
        return;
    }
    if (!ttsPage_->commitSave()) {
        failOn(2, QString::fromUtf8("语音播报配置写入失败：请重试。"));
        return;
    }

    QJsonObject patch;
    patch["backend"] = backend;
    patch["asr_language"] = language_->currentData().toString();
    const QString kbKey = kbHotkey_->currentData().toString();
    if (kbKey == QStringLiteral("off")) {
        patch["keyboard_hotkey"] = QJsonObject{{"enabled", false}};
    } else {
        const QStringList parts = kbKey.split(QLatin1Char('+'));
        QJsonArray mods;
        for (int i = 0; i < parts.size() - 1; ++i) {
            mods.append(parts.at(i));
        }
        patch["keyboard_hotkey"] =
            QJsonObject{{"enabled", true},
                        {"mods", mods},
                        {"vk", parts.last().toInt()}};
    }
    patch["paste"] = paste_->isChecked();
    patch["auto_enter"] = autoEnter_->isChecked();
    if (!store_->updateVoice(patch)) {
        failOn(-1, QString::fromUtf8("保存失败：无法写入 config.json"));
        return;
    }
    QJsonObject mediaPatch;
    mediaPatch["enabled"] = headset_->isChecked();
    if (!store_->updateMediaVoice(mediaPatch)) {
        failOn(-1, QString::fromUtf8("保存失败：无法写入 config.json"));
        return;
    }
    emit saved();
    accept();
}
