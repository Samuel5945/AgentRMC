#pragma once

#include <QString>
#include <QStringList>
#include <QJsonArray>
#include <QVector>

struct AppEntry {
    QString id;
    QString name;
    QStringList aliases;
    QStringList shortcuts;
    QString aumid;
    QString customPath;  // 自定义应用的可执行/快捷方式/URL；空 = 内置表条目
};

struct AppTarget {
    bool found = false;
    QString kind;     // url / shortcut / aumid
    QString target;
    QString detail;   // 给人看的来源说明
};

// 「开始菜单 / 桌面」两个默认来源目录里的可选项（添加自定义应用时直接挑）。
struct AppSourceItem {
    QString name;    // 快捷方式/文件名（不带后缀）
    QString path;    // 绝对路径（.lnk / .url / .exe …）
    QString folder;  // 来源目录里的分组（如 7-Zip / 开始菜单 / 桌面），用来区分同名项
};

struct AppVoiceMatch {
    bool matched = false;    // 这句话是「打开某应用」的指令
    bool resolved = false;   // 找到了能启动的东西
    bool builtin = false;    // 命中内置应用表
    QString appId;
    QString name;
    AppTarget target;
};

struct AppLaunchResult {
    bool matched = false;
    bool ok = false;
    QString appId;
    QString name;
    QString error;
};

class AppLauncher {
public:
    static const QVector<AppEntry> &catalog();
    // 应用页专用：已卸载的内置应用不出现（自定义应用一律保留）。
    // 与 catalog() 分开：后者是身份表，语音识别 / 预设 / 自定义应用都读它，
    // 在那里过滤会让「能语音叫出哪些应用」变成由本机装了什么决定。
    static const QVector<AppEntry> &appPageCatalog();
    static QStringList appIds();
    static const AppEntry *findApp(const QString &id);
    static QString nameOf(const QString &id);

    // 自定义应用（ui.custom_apps）：MainWindow 启动时、应用页增删后调用。
    // 目录 = 内置表 + 自定义，keymap 的应用动作下拉也会跟着带上。
    static void setCustomApps(const QVector<AppEntry> &apps);
    static QVector<AppEntry> parseCustomApps(const QJsonArray &raw);
    // 应用页手动移除的内置应用（ui.hidden_apps，存 app id）。只影响应用页可见列表，
    // 语音识别 / 按键预设仍按完整 catalog() 走——这是「从页面删掉」，不是卸载/禁用。
    static void setHiddenApps(const QStringList &ids);
    static QStringList hiddenApps();
    static QStringList parseHiddenApps(const QJsonArray &raw);

    // 两个默认来源目录（"startmenu" / "desktop"）：扫描里面的应用/快捷方式，
    // 供原生应用页和 Web 端添加应用时直接挑选。roots 仅测试/特殊场景显式指定。
    static QStringList sourceRoots(const QString &source);
    static QVector<AppSourceItem> sourceItems(
        const QString &source, const QStringList &roots = {});

    static AppTarget resolve(const QString &id);
    static AppTarget resolve(const AppEntry &entry);
    static bool launch(const QString &id, QString *error = nullptr);

    // exe 名 → 应用 id 的桥：AgentWindow 只认 exe，遥控器/AppLauncher 只认
    // appId，派发时要用「遥控器那套启动能力」把宿主拉起来，就得先对上号。
    // 先比自定义应用的路径 basename，再比内置表的 id 与开始菜单名（去空格）。
    static QString appIdForExe(const QString &exe);

    static AppVoiceMatch matchVoice(const QString &text);
    static AppLaunchResult runVoice(const QString &text);

    // 开始菜单是运行时扫描的，装/删应用后用它重新扫一遍。
    static void refreshCache();

    static QString normalize(const QString &text);
};
