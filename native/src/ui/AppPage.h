#pragma once

#include <QFrame>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QStringList>

class QLabel;
class QLayout;
class QPushButton;
class ProfileStore;
class ToggleSwitch;

class AppPage final : public QFrame {
    Q_OBJECT

public:
    explicit AppPage(ProfileStore *store, QWidget *parent = nullptr);

    // WebView 外壳 / 手机页共用同一份状态与动作入口（动作由 MainWindow
    // handleAppAction 统一分发；页面只负责画和发命令）。
    QJsonObject webState();
    // 手机页图标（GET /m/appicon?id=）：按 id 返回高分辨率 PNG 字节；
    // 未知 id / 空图标返回空。图标版本号随 rebuild 递增，URL 带它做缓存失效。
    QByteArray webIconPng(const QString &id);
    // 目录内应用已解析的真实图标（iconCache_，不含手绘占位）；供待办头像使用。
    QIcon iconForAppId(const QString &id) const { return iconCache_.value(id); }
    qint64 webIconRev() const { return iconRev_; }
    void webLaunch(const QString &id);
    QJsonObject webAddApp(const QString &name, const QString &path,
                          const QJsonValue &aliases);
    QJsonObject webRemoveApp(const QString &name, const QString &path);
    QJsonObject webHideApp(const QString &id);
    QJsonObject webRestoreHidden(const QString &id = QString());
    QJsonObject webRescan();
    QJsonObject webSources(const QString &source);
    QJsonObject webPickFile();
    void webSetVoiceLaunch(bool on);
    void webSetSystemControl(bool on);

signals:
    void launched(const QString &name, bool ok, const QString &error);
    // 自定义/隐藏名单或扫描结果变了：桌面 WebView 立即重推整份 state。
    void changed();

private:
    void rebuild();
    void updateHeaderIcons();
    // 弹「开始菜单 / 桌面 / 名称 / 路径 / 别名」深色小对话框，存进
    // ui.custom_apps 并立即生效。
    void addCustomApp();
    void removeCustomApp(const QString &name, const QString &path);
    void hideBuiltinApp(const QString &id, const QString &name);
    void restoreHidden();
    bool addCustomEntry(const QString &name, const QString &path,
                        const QStringList &aliases, QString *error);
    void persistCustomApps(const QJsonArray &apps);
    void persistHiddenApps(const QStringList &ids);

    ProfileStore *store_ = nullptr;
    QLayout *rows_ = nullptr;
    QLabel *summary_ = nullptr;
    QPushButton *restoreBtn_ = nullptr;
    QPushButton *addBtn_ = nullptr;
    QPushButton *rescanBtn_ = nullptr;
    QPushButton *editBtn_ = nullptr;
    bool editing_ = false;
    ToggleSwitch *voiceSwitch_ = nullptr;
    ToggleSwitch *systemSwitch_ = nullptr;
    // app id -> 图标。真实图标只解析一次；首帧解析不到时画占位（不缓存）。
    QHash<QString, QIcon> iconCache_;
    // app id -> 图标 data URL，给 WebView 外壳当 <img src>；rebuild 时刷新。
    QHash<QString, QString> iconUrls_;
    // app id -> 解析后的 QIcon（含占位兜底），手机页 /m/appicon 按需转 PNG。
    QHash<QString, QIcon> iconSources_;
    QHash<QString, QByteArray> webIconCache_;
    qint64 iconRev_ = 0;
};
