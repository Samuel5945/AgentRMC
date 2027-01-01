#include "VoiceWindow.h"

#include "DispatchPicker.h"

#include "Toast.h"
#include "TtsSettingsDialog.h"
#include "VoiceSettingsDialog.h"
#include "core/Profiles.h"
#include "core/ThemeManager.h"
#include "core/VoiceController.h"
#include "core/VoiceSettings.h"

#include <QActionGroup>
#include <QApplication>
#include <QJsonArray>
#include <QClipboard>
#include <QCloseEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QImage>
#include <QMenu>
#include <QMouseEvent>
#include <QPixmap>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>

namespace {

// 自绘控件也必须走调色板：写死深色的话，classic 浅色下会露出黑底，
// 而子控件（QSS 令牌）已经翻成浅底深字，两边叠在一起谁都读不出。
// token 缺失/解析不了才回落到深色原值，别画成透明。
QColor paletteColor(const QString &token, const QColor &fallback) {
    const QColor color = ThemeManager::instance().color(token);
    return color.isValid() ? color : fallback;
}

// 14x14 逻辑尺寸的 2x 高清麦克风图标（胶囊麦头 + 下半圆托弧 + 立杆底座）。
QIcon makeMicIcon(const QColor &color) {
    QPixmap pm(28, 28);
    pm.setDevicePixelRatio(2.0);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal cx = 7.0, iconTop = 1.4, headW = 4.2, headH = 6.4;
    p.setPen(Qt::NoPen);
    p.setBrush(color);
    p.drawRoundedRect(QRectF(cx - headW / 2.0, iconTop, headW, headH),
                      headW / 2.0, headW / 2.0);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(color, 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawArc(QRectF(cx - 4.2, iconTop + 1.8, 8.4, 7.4), 180 * 16, 180 * 16);
    p.drawLine(QPointF(cx, iconTop + 9.2), QPointF(cx, iconTop + 11.6));
    p.drawLine(QPointF(cx - 2.8, iconTop + 11.6),
               QPointF(cx + 2.8, iconTop + 11.6));
    return QIcon(pm);
}

// 与 Agent 会话 composer 的 CHAT_ICONS.send 同形纸飞机线性图标。
QPixmap makePlanePixmap(const QColor &color) {
    QPixmap pm(28, 28);
    pm.setDevicePixelRatio(2.0);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    const qreal k = 14.0 / 24.0;
    path.moveTo(4 * k, 12 * k);
    path.lineTo(20 * k, 5 * k);
    path.lineTo(13.7 * k, 21 * k);
    path.lineTo(10.8 * k, 14.6 * k);
    path.closeSubpath();
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(color, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(path);
    return pm;
}

QIcon makeSendIcon(const QColor &color, const QColor &disabledColor) {
    QIcon ic;
    ic.addPixmap(makePlanePixmap(color), QIcon::Normal);
    ic.addPixmap(makePlanePixmap(disabledColor), QIcon::Disabled);
    return ic;
}

QIcon makeChevronIcon(const QColor &color) {
    QPixmap pm(24, 24);
    pm.setDevicePixelRatio(2.0);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(color, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    QPainterPath path;
    path.moveTo(3.2, 4.8);
    path.lineTo(6.0, 7.6);
    path.lineTo(8.8, 4.8);
    p.drawPath(path);
    return QIcon(pm);
}

QString currentBackendLabel(const ProfileStore *store) {
    const QString key = store->voiceConfig().value("backend").toString();
    if (key == QStringLiteral("sensevoice")) return QStringLiteral("SenseVoice");
    if (key == QStringLiteral("qwen3")) return QStringLiteral("Qwen3");
    if (key == QStringLiteral("api")) return QStringLiteral("云端 ASR");
    return QStringLiteral("转发快捷键");
}

// 仿 OpenSquilla chat-model-routing-btn 的模型胶囊：小圆点 + 省略模型名 + chevron。
// 不需要自定义信号，因此不挂 Q_OBJECT（省去额外 moc 步骤）。
class ModelChipButton final : public QPushButton {
public:
    using QPushButton::QPushButton;

    QSize sizeHint() const override {
        QFont f = font();
        f.setPixelSize(11);
        f.setWeight(QFont::Medium);
        const int tw = QFontMetrics(f).horizontalAdvance(text());
        return QSize(qBound(92, tw + 44, 180), 30);
    }
    QSize minimumSizeHint() const override { return QSize(80, 30); }

protected:
    void paintEvent(QPaintEvent *event) override {
        Q_UNUSED(event);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF box = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        if (underMouse()) {
            p.setPen(QPen(paletteColor(QStringLiteral("w18"), QColor(128, 128, 128, 46)), 1));
            p.setBrush(paletteColor(QStringLiteral("w10"), QColor(128, 128, 128, 25)));
            p.drawRoundedRect(box, 8, 8);
        }
        const bool active = property("chipActive").isValid()
                                ? property("chipActive").toBool()
                                : true;
        const QColor dotColor = paletteColor(active ? "accent" : "faint",
                                             QColor(79, 140, 255));
        p.setPen(Qt::NoPen);
        p.setBrush(dotColor);
        p.drawEllipse(QRectF(9.0, height() / 2.0 - 2.5, 5.0, 5.0));

        QFont f = font();
        f.setPixelSize(11);
        f.setWeight(QFont::Medium);
        p.setFont(f);
        const QFontMetrics fm(f);
        const qreal xText = 19.0;
        const qreal reserveRight = 23.0;
        const qreal avail = qMax(8.0, width() - xText - reserveRight);
        const QString shown = fm.elidedText(text(), Qt::ElideRight, int(avail));
        p.setPen(paletteColor(active ? "text.soft" : "text.dim",
                              QColor(0x8b, 0x94, 0x9e)));
        p.drawText(QRectF(xText, 0, avail, height()),
                   Qt::AlignLeft | Qt::AlignVCenter, shown);

        const qreal cx = width() - 12.0;
        const qreal cy = height() / 2.0;
        QPainterPath chev;
        chev.moveTo(cx - 3.4, cy - 1.7);
        chev.lineTo(cx, cy + 1.8);
        chev.lineTo(cx + 3.4, cy - 1.7);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(paletteColor("muted", QColor(0x8b, 0x94, 0x9e)), 1.3,
                      Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(chev);
    }
};

// 顶部拖拽条（同主窗 TitleBar 的做法）。
class DragStrip final : public QWidget {
public:
    explicit DragStrip(QWidget *parent, bool movable = true)
        : QWidget(parent), movable_(movable) {}

protected:
    void mousePressEvent(QMouseEvent *event) override {
        // 嵌入主窗时拖_header_会拖走整个主窗：嵌入态不启动系统移动。
        if (!movable_) {
            QWidget::mousePressEvent(event);
            return;
        }
        // 本控件是子控件，自己的 windowHandle() 是空的；必须从顶层窗口拿。
        if (event->button() == Qt::LeftButton) {
            if (auto *handle = window()->windowHandle()) {
                handle->startSystemMove();
                event->accept();
                return;
            }
        }
        QWidget::mousePressEvent(event);
    }

private:
    bool movable_ = true;
};

}  // namespace

VoiceWindow::VoiceWindow(VoiceController *voice, ProfileStore *store,
                         QWidget *parent, bool embedded)
    : QWidget(parent), voice_(voice), store_(store), embedded_(embedded) {
    hintSeen_ = store_->uiBool(QStringLiteral("voice_hint_seen"), false);
    setObjectName(embedded ? QStringLiteral("voiceWindowEmbedded")
                           : QStringLiteral("voiceWindow"));
    setWindowTitle(QString::fromUtf8("AgentRMC 语音"));
    if (embedded_) {
        // 主窗左栏的一页：普通子控件、随栏宽伸缩，不要顶层窗口那套。
        setWindowFlags(Qt::Widget);
        setAttribute(Qt::WA_StyledBackground);
        // 不设显式 minimum：让布局 minimumSizeHint 传给外层 QScrollArea，
        // 空间不够时出滚动条而不是把控件压到重叠（真机踩坑）。
        setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
    } else {
        setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
        // qss 里给了 12px 圆角，透明背景才能圆出效果；plain QWidget 要显式开 StyledBackground。
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_StyledBackground);
        setFixedSize(380, 560);
    }

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *header = new DragStrip(this, !embedded_);
    header->setObjectName(embedded_ ? QStringLiteral("voiceHeaderEmbedded")
                                    : QStringLiteral("voiceHeader"));
    header->setFixedHeight(embedded_ ? 36 : 44);
    auto *head = new QHBoxLayout(header);
    head->setContentsMargins(14, 0, 10, 0);
    head->setSpacing(8);
    statusDot_ = new QLabel;
    statusDot_->setFixedSize(8, 8);
    refreshStatusDot();
    auto *title = new QLabel(QString::fromUtf8("语音"));
    title->setObjectName("brand");
    auto *full = new QPushButton(QString::fromUtf8("完整界面"));
    full->setObjectName("ghostText");
    full->setCursor(Qt::PointingHandCursor);
    full->setToolTip(QString::fromUtf8("切回完整主界面"));
    connect(full, &QPushButton::clicked, this, &VoiceWindow::fullUiRequested);
    auto *modelBtn = new QPushButton(QString::fromUtf8("模型设置"));
    modelBtn->setObjectName("ghostText");
    modelBtn->setCursor(Qt::PointingHandCursor);
    modelBtn->setToolTip(QString::fromUtf8(
        "模型设置：识别 ASR / 对话 LLM / 语音播报 / 通用"));
    connect(modelBtn, &QPushButton::clicked, this, &VoiceWindow::openModelSettings);
    auto *minBtn = new QToolButton;
    minBtn->setText(QString::fromUtf8("—"));
    minBtn->setObjectName("winBtn");
    minBtn->setFixedSize(28, 24);
    minBtn->setCursor(Qt::PointingHandCursor);
    connect(minBtn, &QToolButton::clicked, this, &QWidget::showMinimized);
    auto *closeBtn = new QToolButton;
    closeBtn->setText(QString::fromUtf8("✕"));
    closeBtn->setObjectName("closeBtn");
    closeBtn->setFixedSize(28, 24);
    closeBtn->setCursor(Qt::PointingHandCursor);
    // 走 close()：收面板 = 回托盘并把桌宠叫出来，和标题栏 ✕ 语义一致。
    connect(closeBtn, &QToolButton::clicked, this, &QWidget::close);
    head->addWidget(statusDot_);
    head->addWidget(title);
    head->addStretch(1);
    if (embedded_) {
        // 嵌入态：窗口按钮没意义；给一个切回遥控器卡的入口。
        full->hide();
        minBtn->hide();
        closeBtn->hide();
        auto *back = new QPushButton(QString::fromUtf8("遥控器"));
        back->setObjectName("ghostText");
        back->setCursor(Qt::PointingHandCursor);
        back->setToolTip(QString::fromUtf8("把左栏这块切回遥控器卡"));
        connect(back, &QPushButton::clicked, this,
                &VoiceWindow::embedExitRequested);
        head->addWidget(modelBtn);
        head->addWidget(back);
    } else {
        head->addWidget(modelBtn);
        head->addWidget(full);
        head->addWidget(minBtn);
        head->addWidget(closeBtn);
    }
    root->addWidget(header);

    auto *body = new QVBoxLayout;
    body->setContentsMargins(embedded_ ? 10 : 20, embedded_ ? 6 : 10,
                             embedded_ ? 10 : 20, embedded_ ? 8 : 14);
    body->setSpacing(embedded_ ? 4 : 8);

    // 语音入口收进底部「语音按钮」，上方不再占一条大波形，历史区直接跟着选择器。
    // 宿主/任务会话紧贴波形下面，中间不隔文字。
    picker_ = new DispatchPicker(store_);
    body->addWidget(picker_);
    // 常态提示（点击说话/录音中/未监听）已在波形键上直接显示；这里只在转写中、
    // 太短、未识别等非常态反馈时短暂出现，不再常驻操作说明行。
    stateLabel_ = new QLabel;
    stateLabel_->setObjectName("voiceStateLine");
    stateLabel_->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    stateLabel_->setWordWrap(true);
    stateLabel_->setVisible(false);
    body->addWidget(stateLabel_);
    refreshHint();
    refreshTalkBtn();

    // 对话块：只留历史（最新一条在最上面，点击历史行即复制）。不再单独留
    // 一个「当前转写」框：它显示的就是历史第 0 条，等于同一句话显示两遍。
    history_ = new QListWidget;
    history_->setObjectName("voiceHistory");
    history_->setFrameShape(QFrame::NoFrame);
    history_->setSelectionMode(QAbstractItemView::NoSelection);
    history_->setFocusPolicy(Qt::NoFocus);
    history_->setWordWrap(true);
    history_->setSpacing(2);
    // 原生滚动条又粗又突兀：藏掉，滚轮照常滚（全局 QSS 也已宽/高 0）。
    history_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    history_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    history_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    history_->setTextElideMode(Qt::ElideNone);
    // 历史行点击即复制：全价面板唯一的复制入口（复制最近一条就是点第一行）。
    connect(history_, &QListWidget::itemClicked, this,
            [this](QListWidgetItem *item) {
                copyText(item->data(Qt::UserRole).toString());
            });
    body->addWidget(history_, 1);

    // 输入卡对齐 .cbox + OpenSquilla 工具行：卡内上方输入、下方一行控件。
    // 左组是「麦克风 + 小▾」分裂按钮（小▾选语音模型），中间是语言模型胶囊（模型名 + 下拉），
    // 右侧是圆形发送键；设置入口只在页眉或弹出菜单底部，不占常驻按钮位。
    auto *composer = new QWidget;
    composer->setObjectName(QStringLiteral("voiceComposer"));
    composer->setAttribute(Qt::WA_StyledBackground);
    auto *compLay = new QVBoxLayout(composer);
    compLay->setContentsMargins(10, 8, 10, 8);
    compLay->setSpacing(6);

    typed_ = new QLineEdit;
    typed_->setObjectName("voiceTyped");
    typed_->setPlaceholderText(QString::fromUtf8("说一句话，Enter 发送"));
    typed_->setClearButtonEnabled(true);
    // placeholder 颜色不吃 QSS：跟主题手动同步，深色下别黑字黑底。
    const auto syncPlaceholder = [this](const Theme &) {
        QPalette pal = typed_->palette();
        pal.setColor(QPalette::PlaceholderText,
                     paletteColor(QStringLiteral("text.dim"),
                                  QColor(0x8b, 0x94, 0x9e)));
        typed_->setPalette(pal);
    };
    syncPlaceholder(ThemeManager::instance().current());
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this,
            syncPlaceholder);
    connect(typed_, &QLineEdit::returnPressed, this, &VoiceWindow::submitTyped);
    compLay->addWidget(typed_, 0);

    auto *crow = new QHBoxLayout;
    crow->setContentsMargins(0, 0, 0, 0);
    crow->setSpacing(4);

    talkBtn_ = new QPushButton;
    talkBtn_->setObjectName(QStringLiteral("voiceTalkBtn"));
    talkBtn_->setCheckable(true);
    talkBtn_->setAccessibleName(QString::fromUtf8("语音"));
    talkBtn_->setFixedSize(30, 30);
    talkBtn_->setCursor(Qt::PointingHandCursor);
    connect(talkBtn_, &QPushButton::clicked, this, [this] {
        if (!listening_) {
            toast_->showText(QString::fromUtf8(
                "还没开始监听：点主界面右上角「未监听」胶囊开启"));
            return;
        }
        voice_->mediaToggle();
    });
    crow->addWidget(talkBtn_, 0);

    asrMenuBtn_ = new QPushButton;
    asrMenuBtn_->setObjectName(QStringLiteral("voiceSubBtn"));
    asrMenuBtn_->setAccessibleName(QString::fromUtf8("选择语音模型"));
    asrMenuBtn_->setFixedSize(20, 30);
    asrMenuBtn_->setCursor(Qt::PointingHandCursor);
    connect(asrMenuBtn_, &QPushButton::clicked, this, &VoiceWindow::showAsrMenu);
    crow->addWidget(asrMenuBtn_, 0);

    crow->addSpacing(6);

    llmChip_ = new ModelChipButton;
    llmChip_->setObjectName(QStringLiteral("voiceLlmChip"));
    llmChip_->setAttribute(Qt::WA_Hover, true);
    llmChip_->setFixedHeight(30);
    llmChip_->setMinimumWidth(88);
    llmChip_->setMaximumWidth(180);
    llmChip_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    llmChip_->setCursor(Qt::PointingHandCursor);
    llmChip_->setToolTip(QString::fromUtf8(
        "语言模型：选模型开启对话并用该模型回复；选关闭对话只转写粘贴"));
    connect(llmChip_, &QPushButton::clicked, this, &VoiceWindow::showLlmMenu);
    crow->addWidget(llmChip_, 0);
    crow->addStretch(1);

    sendBtn_ = new QPushButton;
    sendBtn_->setObjectName(QStringLiteral("voiceSend"));
    sendBtn_->setFixedSize(28, 28);
    sendBtn_->setIconSize(QSize(15, 15));
    sendBtn_->setAccessibleName(QString::fromUtf8("发送"));
    sendBtn_->setToolTip(QString::fromUtf8("发送（Enter）"));
    sendBtn_->setCursor(Qt::PointingHandCursor);
    connect(sendBtn_, &QPushButton::clicked, this, &VoiceWindow::submitTyped);
    sendBtn_->setEnabled(!typed_->text().trimmed().isEmpty());
    connect(typed_, &QLineEdit::textChanged, this, [this](const QString &) {
        if (sendBtn_ != nullptr) {
            sendBtn_->setEnabled(!typed_->text().trimmed().isEmpty());
        }
    });
    crow->addWidget(sendBtn_, 0);

    compLay->addLayout(crow);
    body->addWidget(composer);
    refreshTalkBtn();

    root->addLayout(body, 1);

    toast_ = new Toast(this);


    connect(voice_, &VoiceController::stateChanged, this,
            [this](const QString &state, const QString &detail) {
                recording_ = state == QStringLiteral("recording");
                refreshTalkBtn();
                refreshStatusDot();
                if (recording_ && !hintSeen_) {
                    hintSeen_ = true;
                    store_->setUiBool(QStringLiteral("voice_hint_seen"), true);
                    refreshHint();
                }
                const bool idleReady =
                    state == QStringLiteral("idle") &&
                    (detail.isEmpty() || detail == QStringLiteral("就绪"));
                const bool show = !recording_ && !idleReady && !detail.isEmpty();
                stateLabel_->setVisible(show);
                if (show) {
                    stateLabel_->setText(detail);
                    const bool warn =
                        detail.contains(QString::fromUtf8("太短")) ||
                        detail.contains(QString::fromUtf8("未"));
                    stateLabel_->setStyleSheet(
                        warn ? QStringLiteral("color:%1;").arg(
                                   ThemeManager::instance().css(QStringLiteral("warn")))
                             : QString());
                }
            });
    connect(voice_, &VoiceController::transcribed, this,
            [this](const QString &text, int costMs) {
                pushHistory(text, costMs);
            });
    connect(voice_, &VoiceController::optionsChanged, this, [this] {
        refreshHint();
        refreshTalkBtn();
    });
    connect(voice_, &VoiceController::chatModeChanged, this, [this](bool) {
        refreshTalkBtn();
    });
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this,
            [this](const Theme &) {
                // 嵌入态在外壳模式下藏着：自绘重画留到露脸时（showEvent）。
                if (!isVisible()) {
                    themePaintDirty_ = true;
                    return;
                }
                refreshThemePaint();
            });
    connect(voice_, &VoiceController::eventReady, this,
            [this](const QString &kind, const QString &text) {
                if (kind == QStringLiteral("error")) {
                    toast_->showText(text);
                }
            });
}

void VoiceWindow::setListeningUi(bool listening) {
    listening_ = listening;
    refreshTalkBtn();
    refreshHint();
}

void VoiceWindow::refreshHint() {
    const VoiceOptions options = voice_->options();
    QString hotkey;
    if (options.kbHotkeyEnabled) {
        hotkey = QStringLiteral("热键 %1 也可以随时开始").arg(
            voiceComboText(options.kbHotkeyMods, options.kbHotkeyVk));
    }
    // 说明常态收进悬浮提示兜底；页面上只留给首次使用的人。
    QString tip = QStringLiteral("语音（当前：%1）：点击说话，再点结束")
                      .arg(currentBackendLabel(store_));
    if (!hotkey.isEmpty()) {
        tip += QStringLiteral("\n") + hotkey;
    }
    if (!listening_) {
        tip += QStringLiteral("\n先点右上角「未监听」开启监听");
    }
    if (talkBtn_ != nullptr) {
        talkBtn_->setToolTip(tip);
    }
}

void VoiceWindow::refreshStatusDot() {
    statusDot_->setStyleSheet(
        QStringLiteral("background:%1;border-radius:4px;")
            .arg(recording_
                     ? ThemeManager::instance().css(QStringLiteral("ok"))
                     : ThemeManager::instance().css(QStringLiteral("accent"))));
}

void VoiceWindow::refreshTalkBtn() {
    if (talkBtn_ != nullptr) {
        const char *tokenName = recording_ ? "danger" : (listening_ ? "text.dim" : "faint");
        const QColor iconColor = paletteColor(QString::fromLatin1(tokenName),
                                              QColor(0x8b, 0x94, 0x9e));
        {
            const QSignalBlocker block(talkBtn_);
            talkBtn_->setChecked(recording_);
        }
        talkBtn_->setIcon(makeMicIcon(iconColor));
        talkBtn_->setIconSize(QSize(16, 16));
    }
    if (asrMenuBtn_ != nullptr) {
        asrMenuBtn_->setIcon(makeChevronIcon(
            paletteColor("text.dim", QColor(0x8b, 0x94, 0x9e))));
        asrMenuBtn_->setIconSize(QSize(12, 12));
        asrMenuBtn_->setToolTip(QString::fromUtf8("语音模型（当前：%1，点击更换）")
                                    .arg(currentBackendLabel(store_)));
    }
    if (llmChip_ != nullptr) {
        const bool on = voice_->chatMode();
        QString model = store_->voiceConfig().value("llm_api").toObject().value("model").toString().trimmed();
        if (model.isEmpty()) {
            model = QStringLiteral("mimo-v2.6-flash");
        }
        llmChip_->setProperty("chipActive", on);
        llmChip_->setText(on ? model : QString::fromUtf8("关闭对话"));
        llmChip_->updateGeometry();
        llmChip_->setAccessibleName(on ? model : QString::fromUtf8("关闭对话"));
    }
    if (sendBtn_ != nullptr) {
        sendBtn_->setIcon(makeSendIcon(
            paletteColor(QStringLiteral("on.accent"), QColor(Qt::white)),
            paletteColor("faint", QColor(0x8b, 0x94, 0x9e))));
    }
}

void VoiceWindow::openModelSettings() {
    auto *dialog = new VoiceSettingsDialog(store_, this);
    const auto apply = [this] {
        voice_->reload();
        refreshHint();
        refreshTalkBtn();
    };
    connect(dialog, &VoiceSettingsDialog::saved, this, apply);
    connect(dialog, &VoiceSettingsDialog::optionsApplied, this, apply);
    dialog->exec();
    dialog->deleteLater();
}

void VoiceWindow::selectVoiceBackend(const QString &key) {
    if (key.isEmpty()) {
        return;
    }
    store_->updateVoice(QJsonObject{{"backend", key}});
    voice_->reload();
    refreshHint();
    refreshTalkBtn();
    if (key == QStringLiteral("api") && !voice_->modelReady()) {
        toast_->showText(
            QString::fromUtf8("云端 ASR 还没配好：模型设置 → 识别 ASR 填模型和 Key"),
            3600);
        return;
    }
    toast_->showText(QString::fromUtf8("语音识别模型已切换"), 2200);
}

void VoiceWindow::selectLlmOption(const QString &model) {
    if (model.isEmpty()) {
        store_->setUiBool(QStringLiteral("pet_chat"), false);
        voice_->setChatMode(false);
        toast_->showText(voice_->chatModeSwitchText(false), 3000);
    } else {
        QJsonObject llmApi = store_->voiceConfig().value("llm_api").toObject();
        llmApi["model"] = model;
        store_->updateVoice(QJsonObject{{"llm_api", llmApi}});
        store_->setUiBool(QStringLiteral("pet_chat"), true);
        voice_->reload();
        voice_->setChatMode(true);
        toast_->showText(voice_->chatModeSwitchText(true), 3600);
    }
    refreshTalkBtn();
}

void VoiceWindow::showAsrMenu() {
    QMenu menu(this);
    auto *group = new QActionGroup(&menu);
    group->setExclusive(true);
    const QString cur = store_->voiceConfig().value("backend").toString();
    const QList<QPair<QString, QString>> items = {
        {QStringLiteral("hotkey"), QString::fromUtf8("转发当前应用热键")},
        {QStringLiteral("sensevoice"), QStringLiteral("本地 SenseVoice")},
        {QStringLiteral("qwen3"), QString::fromUtf8("本地 Qwen3-ASR")},
        {QStringLiteral("api"), QString::fromUtf8("云端 ASR")}};
    for (const auto &it : items) {
        QAction *act = menu.addAction(it.second);
        act->setCheckable(true);
        act->setChecked(cur == it.first);
        group->addAction(act);
        const QString key = it.first;
        connect(act, &QAction::triggered, this,
                [this, key] { selectVoiceBackend(key); });
    }
    menu.addSeparator();
    QAction *cfg = menu.addAction(QString::fromUtf8("模型设置…"));
    connect(cfg, &QAction::triggered, this, &VoiceWindow::openModelSettings);
    const QSize ms = menu.sizeHint();
    menu.exec(asrMenuBtn_->mapToGlobal(QPoint(0, 0)) - QPoint(0, ms.height() + 6));
}

void VoiceWindow::showLlmMenu() {
    QMenu menu(this);
    auto *group = new QActionGroup(&menu);
    group->setExclusive(true);
    const bool on = voice_->chatMode();
    QString curModel = store_->voiceConfig().value("llm_api").toObject().value("model").toString().trimmed();
    if (curModel.isEmpty()) {
        curModel = QStringLiteral("mimo-v2.6-flash");
    }
    QAction *offAct = menu.addAction(QString::fromUtf8("关闭对话（只转写粘贴）"));
    offAct->setCheckable(true);
    offAct->setChecked(!on);
    group->addAction(offAct);
    connect(offAct, &QAction::triggered, this,
            [this] { selectLlmOption(QString()); });

    menu.addSeparator();
    QStringList names = {QStringLiteral("mimo-v2.6-flash"),
                         QStringLiteral("mimo-v2.6-pro"),
                         QStringLiteral("gpt-4o-mini"),
                         QStringLiteral("deepseek-chat")};
    if (!names.contains(curModel)) {
        names.prepend(curModel);
    }
    for (const QString &name : names) {
        QAction *act = menu.addAction(name);
        act->setCheckable(true);
        act->setChecked(on && name == curModel);
        group->addAction(act);
        connect(act, &QAction::triggered, this,
                [this, name] { selectLlmOption(name); });
    }
    menu.addSeparator();
    QAction *cfg = menu.addAction(QString::fromUtf8("对话模型设置…"));
    connect(cfg, &QAction::triggered, this, &VoiceWindow::openModelSettings);
    const QSize ms = menu.sizeHint();
    menu.exec(llmChip_->mapToGlobal(QPoint(0, 0)) - QPoint(0, ms.height() + 6));
}

void VoiceWindow::refreshDispatchMode() {
    picker_->refreshMode();
}

void VoiceWindow::copyText(const QString &text) {
    if (text.isEmpty()) {
        return;
    }
    QApplication::clipboard()->setText(text);
    toast_->showText(QString::fromUtf8("已复制到剪贴板"));
}

void VoiceWindow::pushHistory(const QString &text, int costMs, bool fromAgent) {
    auto *item = new QListWidgetItem(history_);
    // 收发分边：我说的（说话/打字）靠右、用正文色；Agent 回复靠左、用强调色。
    // 耗时只对「我这一句」有意义（识别用了多久），回复那行不带。
    item->setText(fromAgent || costMs <= 0
                      ? text
                      : QStringLiteral("%1  ·  %2s")
                            .arg(text, QString::number(costMs / 1000.0, 'f', 1)));
    item->setData(Qt::UserRole, text);
    item->setData(Qt::UserRole + 1, fromAgent);
    item->setTextAlignment(fromAgent ? Qt::AlignLeft : Qt::AlignRight);
    item->setForeground(historyBrush(fromAgent));
    item->setToolTip(text);
    lastText_ = text;
    history_->insertItem(0, item);
    while (history_->count() > 30) {
        delete history_->takeItem(history_->count() - 1);
    }
}

// 清一色灰字分不清谁说的：发送侧用正文色，接收侧用强调色。换主题要重刷
// （历史项颜色在插入时烘进 item，不跟着 QSS 的 token 走）。
QBrush VoiceWindow::historyBrush(bool fromAgent) {
    return QBrush(QColor(ThemeManager::instance().css(
        fromAgent ? QStringLiteral("accent") : QStringLiteral("text"))));
}

void VoiceWindow::mousePressEvent(QMouseEvent *event) {
    // 面板空白处也能拖走：子控件（按钮/列表）各自吃掉自己的按下事件，
    // 落到这里的就是背景。顶层窗口自己有 windowHandle()。
    if (event->button() == Qt::LeftButton) {
        if (auto *handle = windowHandle()) {
            handle->startSystemMove();
            event->accept();
            return;
        }
    }
    QWidget::mousePressEvent(event);
}

void VoiceWindow::showChatReply(const QString &text) {
    pushHistory(text, 0, true);
}

void VoiceWindow::paintEvent(QPaintEvent *event) {
    Q_UNUSED(event);
    // 顶层透明窗口的 QSS 背景不可靠，照 Toast 的办法自己画圆角底。
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QRectF box = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    if (embedded_) {
        // 嵌入页表面完全交给 QSS（与 QFrame#card 同一条渐变+细边+圆角）：
        // 美术主题的 card.bg 是半透明 rgba，自绘或 #voiceWindow 的 @bg@
        // 兜底都会把它变成死黑板（2026-11-03 鲸鱼娘主题真机）。
        return;
    }

    // 主题带面板背景就先铺图再压暗，保住文字可读；classic 走纯色底。
    const Theme &theme = ThemeManager::instance().current();
    const QImage art = ThemeManager::cachedImage(theme.panelBackground);
    const QColor base =
        paletteColor(QStringLiteral("bg"), QColor(0x0b, 0x0e, 0x14));
    const QColor edge =
        paletteColor(QStringLiteral("w22"), QColor(255, 255, 255, 22));
    if (!art.isNull()) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(base);
        painter.drawRoundedRect(box, 12, 12);
        painter.save();
        QPainterPath clip;
        clip.addRoundedRect(rect(), 12, 12);
        painter.setClipPath(clip);
        // 缓存按 (路径, 尺寸) 判失效：4K 源图每帧 Smooth 现缩太贵。
        if (artScaledPath_ != theme.panelBackground ||
            artScaledSize_ != size()) {
            artScaled_ = art.scaled(size(), Qt::KeepAspectRatioByExpanding,
                                    Qt::SmoothTransformation);
            artScaledPath_ = theme.panelBackground;
            artScaledSize_ = size();
        }
        const QImage &scaled = artScaled_;
        painter.drawImage(
            QRect((width() - scaled.width()) / 2,
                  (height() - scaled.height()) / 2, scaled.width(),
                  scaled.height()),
            scaled);
        // 遮罩跟主窗同一套 backdropDim：深色模式压暗、浅色模式蒙白纱；
        // 深色有可读性下限（鲸鱼娘 0.1 太浅），浅色白纱由主题 dim.light 自定。
        painter.setOpacity(ThemeManager::instance().backdropDim());
        painter.setBrush(ThemeManager::instance().isLightActive()
                             ? QColor(255, 255, 255)
                             : QColor(0x0b, 0x0e, 0x14));
        painter.drawRoundedRect(box, 12, 12);
        painter.restore();
        painter.setOpacity(1.0);
    } else {
        painter.setPen(QPen(edge, 1.0));
        painter.setBrush(base);
        painter.drawRoundedRect(box, 12, 12);
        return;
    }
    painter.setPen(QPen(edge, 1.0));
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(box, 12, 12);
}

void VoiceWindow::showEvent(QShowEvent *event) {
    picker_->refresh();
    QWidget::showEvent(event);
    if (themePaintDirty_) {
        themePaintDirty_ = false;
        refreshThemePaint();
    }
}

void VoiceWindow::refreshThemePaint() {
    // 面板底/麦克风/Toast 是自绘的，不吃 QSS：换配色模式要自己重画。
    refreshStatusDot();
    // 收发气泡的颜色是插入时烘进 item 的，换主题要按方向重刷一遍。
    for (int i = 0; i < history_->count(); ++i) {
        QListWidgetItem *item = history_->item(i);
        item->setForeground(
            historyBrush(item->data(Qt::UserRole + 1).toBool()));
    }
    refreshTalkBtn();
    toast_->update();
    update();
}

void VoiceWindow::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
}

void VoiceWindow::closeEvent(QCloseEvent *event) {
    if (embedded_) {
        // 嵌入页没有「回托盘」语义：交回主窗切回遥控器卡。
        event->ignore();
        emit embedExitRequested();
        return;
    }
    // ✕ 的语义是回托盘，不是退出；真退出走托盘菜单。
    event->ignore();
    hide();
    emit panelHidden();
}

void VoiceWindow::submitTyped() {
    if (typed_ == nullptr) {
        return;
    }
    const QString text = typed_->text().trimmed();
    if (text.isEmpty()) {
        return;
    }
    typed_->clear();
    pushHistory(text, 0);
    emit typedSubmitted(text);
}

QJsonObject VoiceWindow::webState() const {
    QString llmModel = store_->voiceConfig().value("llm_api").toObject().value("model").toString().trimmed();
    if (llmModel.isEmpty()) {
        llmModel = QStringLiteral("mimo-v2.6-flash");
    }
    QJsonArray hist;
    for (int i = 0; i < history_->count(); ++i) {
        const QListWidgetItem *item = history_->item(i);
        hist.append(QJsonObject{
            {QStringLiteral("t"), item->text()},
            {QStringLiteral("full"), item->data(Qt::UserRole).toString()},
            {QStringLiteral("in"), item->data(Qt::UserRole + 1).toBool()}});
    }
    return QJsonObject{
        {QStringLiteral("history"), hist},
        {QStringLiteral("readLastEnabled"), !lastText_.isEmpty()},
        {QStringLiteral("stateLineVisible"), !hintSeen_},
        {QStringLiteral("chatMode"),
         voice_->chatMode()},
        {QStringLiteral("llmModel"), llmModel},
        {QStringLiteral("picker"), picker_->webState()}};
}

void VoiceWindow::webReadLast() {
    if (lastText_.isEmpty()) {
        toast_->showText(QString::fromUtf8("还没有可朗读的内容"));
        return;
    }
    emit speakRequested(lastText_);
}

void VoiceWindow::webSelectAgent(const QString &exe) {
    picker_->webSelectAgent(exe);
}

void VoiceWindow::webSelectMode(const QString &mode) {
    picker_->webSelectMode(mode);
}

void VoiceWindow::webRefreshPicker() {
    picker_->refresh();
}
