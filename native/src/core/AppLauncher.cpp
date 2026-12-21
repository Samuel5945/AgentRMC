#include "AppLauncher.h"

#include "PinyinInitials.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>

#include <cstdio>

#include <algorithm>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>   // IShellItem / SHCreateItemFromParsingName
#include <shlguid.h>  // BHID_EnumItems
#include <shellapi.h>

namespace {

// 说话时的填充词，归一化后直接抹掉：「帮我打开剪映吧」= 「打开剪映」。
const QStringList kFillers = {
    QStringLiteral("帮我"), QStringLiteral("帮忙"),
    QStringLiteral("麻烦"), QStringLiteral("给我"),
    QStringLiteral("请"),   QStringLiteral("一下"),
    QStringLiteral("现在"), QStringLiteral("马上"),
    QStringLiteral("立刻"), QStringLiteral("直接"),
    QStringLiteral("我要"), QStringLiteral("我想"),
    QStringLiteral("谢谢"), QStringLiteral("吧"),
    QStringLiteral("呢"),   QStringLiteral("啊"),
    QStringLiteral("呀"),   QStringLiteral("哦"),
};

// 从长到短：先「切换到」再「切到」。
const QStringList kVerbs = {
    QStringLiteral("切换到"), QStringLiteral("打开"),
    QStringLiteral("启动"),   QStringLiteral("运行"),
    QStringLiteral("开启"),   QStringLiteral("回到"),
    QStringLiteral("调出"),   QStringLiteral("切到"),
    QStringLiteral("开"),
};

QMutex g_cacheMutex;
QHash<QString, QString> g_shortcuts;
bool g_shortcutsBuilt = false;

QStringList startMenuRoots() {
    QStringList roots;
    const QString programData = qEnvironmentVariable("ProgramData");
    if (!programData.isEmpty()) {
        roots << programData +
                     QStringLiteral("/Microsoft/Windows/Start Menu/Programs");
    }
    const QString appData = qEnvironmentVariable("APPDATA");
    if (!appData.isEmpty()) {
        roots << appData +
                     QStringLiteral("/Microsoft/Windows/Start Menu/Programs");
    }
    return roots;
}

QStringList desktopRoots() {
    QStringList roots;
    const auto add = [&roots](const QString &dir) {
        if (dir.isEmpty()) {
            return;
        }
        const QString clean = QDir::cleanPath(dir);
        if (!roots.contains(clean, Qt::CaseInsensitive)) {
            roots << clean;
        }
    };
    add(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation));
    const QString userProfile = qEnvironmentVariable("USERPROFILE");
    if (!userProfile.isEmpty()) {
        add(userProfile + QStringLiteral("/Desktop"));
    }
    const QString publicDir = qEnvironmentVariable("PUBLIC");
    if (!publicDir.isEmpty()) {
        add(publicDir + QStringLiteral("/Desktop"));
    }
    return roots;
}

bool looksLikeUninstall(const QString &flatName) {
    return flatName.contains(QStringLiteral("卸载")) ||
           flatName.startsWith(QStringLiteral("uninstall"));
}

// 调用方持有 g_cacheMutex。
void buildShortcutCache() {
    g_shortcuts.clear();
    for (const QString &root : startMenuRoots()) {
        QDirIterator it(root, {QStringLiteral("*.lnk")}, QDir::Files,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            const QString flat =
                AppLauncher::normalize(QFileInfo(path).completeBaseName());
            if (flat.isEmpty() || looksLikeUninstall(flat)) {
                continue;
            }
            // 后一轮扫的是用户目录，同名时盖掉全体用户的那个。
            g_shortcuts.insert(flat, path);
            // 「PotPlayer 64 bit」「Photoshop 2026」这类带尾巴的名字，把
            // 去尾后的名字也挂上（不覆盖已有键），精确说「打开 potplayer」
            // 和模糊容错都能对上。
            QString alt = flat;
            alt.remove(QRegularExpression(QStringLiteral("(32|64)bit$")));
            alt.remove(QRegularExpression(QStringLiteral("\\d+$")));
            if (alt.size() >= 3 && alt != flat && !g_shortcuts.contains(alt)) {
                g_shortcuts.insert(alt, path);
            }
        }
    }
    g_shortcutsBuilt = true;
}

QString shortcutPath(const QString &flatName) {
    if (flatName.isEmpty()) {
        return {};
    }
    QMutexLocker locker(&g_cacheMutex);
    if (!g_shortcutsBuilt) {
        buildShortcutCache();
    }
    return g_shortcuts.value(flatName);
}

// 目录里的快捷方式名不带版本号（"Adobe Photoshop"），实际 lnk 往往是
// 「Adobe Photoshop 2026」：精确找不到就按前缀找，取键名最大的（版本最新）。
QString shortcutPathByPrefix(const QString &flatName) {
    if (flatName.isEmpty()) {
        return {};
    }
    QMutexLocker locker(&g_cacheMutex);
    if (!g_shortcutsBuilt) {
        buildShortcutCache();
    }
    QString best;
    for (auto it = g_shortcuts.constBegin(); it != g_shortcuts.constEnd();
         ++it) {
        if (!it.key().startsWith(flatName) || it.key() == flatName) {
            continue;
        }
        if (best.isEmpty() || it.key() > best) {
            best = it.key();
        }
    }
    return best.isEmpty() ? QString() : g_shortcuts.value(best);
}

QString firstQuotedPath(const QString &command) {
    const int start = command.indexOf(QLatin1Char('"'));
    if (start < 0) {
        return command.section(QLatin1Char(' '), 0, 0);
    }
    const int end = command.indexOf(QLatin1Char('"'), start + 1);
    if (end < 0) {
        return {};
    }
    return command.mid(start + 1, end - start - 1);
}

// 注册表里的 http 关联 -> 默认浏览器真正的 exe；拿不到就退回「开一个网页」。
QString defaultBrowserExe() {
    const QSettings choice(
        QStringLiteral(
            "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\http\\UserChoice"),
        QSettings::NativeFormat);
    const QString progId = choice.value(QStringLiteral("ProgId")).toString();
    if (progId.isEmpty()) {
        return {};
    }
    const QSettings command(QStringLiteral("HKEY_CLASSES_ROOT\\%1\\shell\\open\\command")
                                .arg(progId),
                            QSettings::NativeFormat);
    // Qt 把注册表的「默认值」键名映射成 "."。
    QString exe = firstQuotedPath(command.value(QStringLiteral(".")).toString());
    if (exe.contains(QStringLiteral("%"))) {
        exe = QDir::cleanPath(exe.replace(QStringLiteral("%1"),
                                          qEnvironmentVariable("SystemRoot")));
    }
    if (exe.isEmpty() || !QFileInfo::exists(exe)) {
        return {};
    }
    if (exe.contains(QStringLiteral("explorer.exe"), Qt::CaseInsensitive)) {
        return {};
    }
    return exe;
}

// 识别引擎常把英文名带个尾巴（"Qoder" → "coder c"）。别名是纯英文时，
// 允许再跟最多两个 ASCII 字母数字；中文尾巴不算（那是接着说的话）。
bool aliasMatches(const QString &want, const QString &alias) {
    if (want == alias) {
        return true;
    }
    if (alias.size() < 4 || !want.startsWith(alias)) {
        return false;
    }
    const QString tail = want.mid(alias.size());
    if (tail.size() > 2) {
        return false;
    }
    for (const QChar ch : tail) {
        if (!ch.isLetterOrNumber() || ch.unicode() >= 128) {
            return false;
        }
    }
    return true;
}

int levenshtein(const QString &a, const QString &b) {
    if (a.isEmpty()) {
        return int(b.size());
    }
    if (b.isEmpty()) {
        return int(a.size());
    }
    std::vector<int> prev(b.size() + 1);
    std::vector<int> cur(b.size() + 1);
    for (int j = 0; j <= int(b.size()); ++j) {
        prev[j] = j;
    }
    for (int i = 1; i <= int(a.size()); ++i) {
        cur[0] = i;
        for (int j = 1; j <= int(b.size()); ++j) {
            const int sub = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, sub});
        }
        std::swap(prev, cur);
    }
    return prev[int(b.size())];
}

// 1.0 = 完全一样，越短的分母让「错一点」的长名字掉分更快。
double similarity(const QString &a, const QString &b) {
    const int longest = int(std::max(a.size(), b.size()));
    if (longest == 0) {
        return 0.0;
    }
    return 1.0 - levenshtein(a, b) / double(longest);
}

namespace {

constexpr const char *kVowels = "aeiouy";

bool isVowel(QChar ch) {
    return ch.unicode() < 128 && (ch == 'a' || ch == 'e' || ch == 'i' ||
                                  ch == 'o' || ch == 'u' || ch == 'y');
}

// 把一个字折进骨架，连续重复的只留一个（buddy 的 dd 不该卡分）。
void pushBone(QString *out, QChar ch) {
    if (!out->isEmpty() && out->back() == ch) {
        return;
    }
    out->append(ch);
}

}  // namespace

// 声母骨架：汉字取拼音首字母（剪映→jy、深度求索→sdqs），ASCII 走辅音骨架
// （去元音，y 按半元音；deepseek→dpsk）。这是第一层容错：
// 「WOKBER」「WRK八点」「剪易」都在这层直接对上。
QString initialBones(const QString &text) {
    QString out;
    out.reserve(text.size());
    for (const QChar ch : text) {
        if (ch.unicode() < 128) {
            if (ch.isLetterOrNumber() && !isVowel(ch)) {
                pushBone(&out, ch);
            }
            continue;
        }
        const QString pinyin = PinyinInitials::of(ch.unicode());
        if (!pinyin.isEmpty()) {
            pushBone(&out, pinyin.front());
        }
    }
    return out;
}

// 全拼骨架：汉字取完整无声调拼音（剪映→jianying），ASCII 仍走辅音骨架。
// 比声母骨架更挑剔，负责「简面 jianmian ≈ 剪映 jianying」这种声母对不上
// 但读音接近的走样。
QString pinyinBones(const QString &text) {
    QString out;
    out.reserve(text.size() * 2);
    for (const QChar ch : text) {
        if (ch.unicode() < 128) {
            if (ch.isLetterOrNumber() && !isVowel(ch)) {
                pushBone(&out, ch);
            }
            continue;
        }
        const QString pinyin = PinyinInitials::of(ch.unicode());
        for (const QChar p : pinyin) {
            pushBone(&out, p);
        }
    }
    return out;
}

// 全拼骨架的分数罚量：全拼路径按 (相似度 - 罚量) 计入，等效门槛抬高到
// 0.65，压住「链机 lianji ≈ 浏览器 liulanqi」这类只是读音有点像的词。
constexpr double kPinyinPenalty = 0.05;

// 汉字口述对纯英文别名时声母骨架容易撞车（「这个应用」的 zgy 蹭 zcode），
// 这条路径要求骨架够长；中文应用名走拼音路径和同文字的别名兜底。
bool wantHasHanChar(const QString &text) {
    for (const QChar ch : text) {
        if (ch.unicode() >= 0x2E80) {
            return true;
        }
    }
    return false;
}

bool aliasIsAscii(const QString &text) {
    for (const QChar ch : text) {
        if (ch.unicode() >= 128) {
            return false;
        }
    }
    return true;
}

// 首字符必须对得上（原样或两种骨架任选其一）：不放行的话
// 「打开 vscode」会蹭到 zcode。全拼骨架要更挑剔（门槛抬高 kPinyinPenalty），
// 不然「打开链机 lianji」会蹭到浏览器 liulanqi。
double aliasScore(const QString &want, const QString &flat) {
    if (want.isEmpty() || flat.isEmpty()) {
        return 0.0;
    }
    double score = 0.0;
    // 原样比对只用于两侧都是纯 ASCII 的场合：汉字和字母逐字比会把
    // 「coder设置」硬凑成 "codercn"（设→c、置→n 各只扣 1 分）。
    if (want.front() == flat.front() && aliasIsAscii(want) && aliasIsAscii(flat)) {
        score = similarity(want, flat);
    }
    const QString wantInit = initialBones(want);
    const QString aliasInit = initialBones(flat);
    const bool shortHanVsAscii = wantHasHanChar(want) && aliasIsAscii(flat) &&
                                 wantInit.size() < 4;
    if (!shortHanVsAscii && !wantInit.isEmpty() && !aliasInit.isEmpty() &&
        wantInit.front() == aliasInit.front()) {
        score = std::max(score, similarity(wantInit, aliasInit));
    }
    const QString wantPinyin = pinyinBones(want);
    const QString aliasPinyin = pinyinBones(flat);
    if (!wantPinyin.isEmpty() && !aliasPinyin.isEmpty() &&
        wantPinyin.front() == aliasPinyin.front()) {
        score = std::max(score, similarity(wantPinyin, aliasPinyin) -
                                    kPinyinPenalty);
    }
    return score;
}

// 模糊档的门槛：分数要够高，还要明显甩开第二名（不同应用之间）。
// 1 - 2/5 这类值在 double 里是 0.59999...，比较必须带容差。
constexpr double kFuzzyMinScore = 0.6;
constexpr double kFuzzyMargin = 0.1;
constexpr double kScoreEpsilon = 1e-9;

QString shortcutDetail(const QString &path) {
    return QStringLiteral("开始菜单 · %1.lnk")
        .arg(QFileInfo(path).completeBaseName());
}

QString shellErrorText(int code) {
    wchar_t *buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                        FORMAT_MESSAGE_FROM_SYSTEM |
                        FORMAT_MESSAGE_IGNORE_INSERTS;
    if (FormatMessageW(flags, nullptr, DWORD(code), 0,
                       reinterpret_cast<LPWSTR>(&buffer), 0, nullptr) > 0 &&
        buffer != nullptr) {
        const QString text = QString::fromWCharArray(buffer).trimmed();
        LocalFree(buffer);
        if (!text.isEmpty()) {
            return text;
        }
    }
    return QStringLiteral("启动失败（错误码 %1）").arg(code);
}

bool launchTarget(const AppTarget &target, QString *error) {
    if (!target.found) {
        if (error != nullptr) {
            *error = QStringLiteral("没有可用的启动目标");
        }
        return false;
    }
    if (target.kind == QStringLiteral("aumid")) {
        return QProcess::startDetached(
            QStringLiteral("explorer.exe"),
            {QStringLiteral("shell:AppsFolder\\") + target.target});
    }
    const QString path = target.kind == QStringLiteral("url")
                             ? target.target
                             : QDir::toNativeSeparators(target.target);
    const std::wstring wide = path.toStdWString();
    const HINSTANCE handle = ShellExecuteW(nullptr, L"open", wide.c_str(),
                                           nullptr, nullptr, SW_SHOWNORMAL);
    const INT_PTR code = reinterpret_cast<INT_PTR>(handle);
    if (code > 32) {
        return true;
    }
    if (error != nullptr) {
        *error = shellErrorText(int(code));
    }
    return false;
}

// AUMID 的包族前缀（剥掉 !AppId 与版本号 _x.y.z.w）。
QString aumidFamilyPrefix(const QString &aumid) {
    QString seg = aumid.section(QLatin1Char('!'), 0, 0);
    static const QRegularExpression version(
        QStringLiteral("_\\d+\\.\\d+\\.\\d+\\.\\d+$"));
    seg.remove(version);
    return seg;
}

// 商店激活名索引（AppsFolder 显示名 + 注册表 AppUserModelID 的精确/族前缀
// 两种形态，全小写）。只在主线程构建（应用页/启动流程都在主线程）；
// COM/注册表失败退化为空索引 → 过滤变成「不过滤」，宁可多显示不误删。
QHash<QString, bool> &appsIndexRef() {
    static QHash<QString, bool> index;
    return index;
}

void buildAppsIndex() {
    QHash<QString, bool> &index = appsIndexRef();
    index.clear();
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        // 首次成功初始化：本线程退出时没人 CoUninitialize，泄漏一个计数，
        // 对常驻 GUI 无所谓；Qt 主线程一般已初始化，走 RPC_E_CHANGED_MODE。
    }
    // ① AppsFolder 显示名（OpenSquilla、Codex…）。
    IShellItem *root = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(
            L"shell:AppsFolder", nullptr, IID_PPV_ARGS(&root))) &&
        root != nullptr) {
        IEnumShellItems *en = nullptr;
        if (SUCCEEDED(root->BindToHandler(nullptr, BHID_EnumItems,
                                          IID_PPV_ARGS(&en))) &&
            en != nullptr) {
            IShellItem *child = nullptr;
            while (en->Next(1, &child, nullptr) == S_OK && child != nullptr) {
                PWSTR name = nullptr;
                if (SUCCEEDED(child->GetDisplayName(SIGDN_NORMALDISPLAY,
                                                    &name)) &&
                    name != nullptr) {
                    index.insert(QString::fromWCharArray(name).toLower(), true);
                    CoTaskMemFree(name);
                }
                child->Release();
                child = nullptr;
            }
            en->Release();
        }
        root->Release();
    }
    // ② 注册表激活属性 AppUserModelID（HKCU 用户包 + HKLM 系统包）：
    //    同时登记「精确 AUMID」与「去版本号族前缀」两种键。
    for (const QString &rootKey :
         {QStringLiteral("HKEY_CURRENT_USER\\Software\\Classes\\ActivatableClasses\\Package"),
          QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\Classes\\ActivatableClasses\\Package")}) {
        const QSettings packages(rootKey, QSettings::NativeFormat);
        const QStringList children = packages.childGroups();
        for (const QString &child : children) {
            const QString rel = child + QStringLiteral("/Properties/AppUserModelID");
            for (const QString &v : packages.value(rel).toStringList()) {
                const QString low = v.toLower();
                if (low.isEmpty()) {
                    continue;
                }
                index.insert(low, true);
                const QString family = aumidFamilyPrefix(low);
                if (!family.isEmpty()) {
                    index.insert(family, true);
                }
            }
        }
    }
}

void invalidateAppsIndex() {
    appsIndexRef().clear();
}

// 开始菜单快捷方式命中（含版本号前缀兜底）。自己拿 g_cacheMutex：
// 唯一调用方 entryPresent 是从 catalog() 来的，那里不持锁。
bool anyShortcutHit(const AppEntry &entry) {
    QMutexLocker locker(&g_cacheMutex);
    if (!g_shortcutsBuilt) {
        buildShortcutCache();
    }
    for (const QString &name : entry.shortcuts) {
        const QString flat = AppLauncher::normalize(name);
        if (flat.isEmpty()) {
            continue;
        }
        if (g_shortcuts.contains(flat)) {
            return true;
        }
        // 前缀兜底同 resolve：目录名不带版本号（Adobe Photoshop → …2026）。
        for (auto it = g_shortcuts.constBegin(); it != g_shortcuts.constEnd();
             ++it) {
            if (it.key().startsWith(flat)) {
                return true;
            }
        }
    }
    return false;
}

// 条目在不在目录里（已卸载的直接不显示）：
// · 自定义：customPath 是文件/lnk 才存在（URL 无法验证，视为在）；
// · 内置：开始菜单有快捷方式，或 AUMID 的族前缀 / 「AUMID!AppId」段
//   命中商店激活名索引；browser 恒在；两者皆无的条目没处可验，保留。
// 读 g_shortcuts 的部分走 anyShortcutHit，那里自己加锁；本函数不持锁，
// 因此可以从 catalog() 里直接调用。
bool entryPresent(const AppEntry &entry, const QHash<QString, bool> &index) {
    if (!entry.customPath.isEmpty()) {
        if (entry.customPath.contains(QStringLiteral("://"))) {
            return true;
        }
        return QFileInfo::exists(entry.customPath);
    }
    if (entry.id == QStringLiteral("browser")) {
        return true;
    }
    if (!entry.shortcuts.isEmpty() && anyShortcutHit(entry)) {
        return true;
    }
    if (!entry.aumid.isEmpty()) {
        if (index.isEmpty()) {
            return true;  // 索引没建起来（无 COM/枚举失败）：不误删
        }
        const QString low = entry.aumid.toLower();
        if (index.contains(aumidFamilyPrefix(low))) {
            return true;
        }
        // 内置表的短 AUMID（com.qoder.app / WorkBuddy.WorkBuddy）在注册表里
        // 常是「键名!AppId」形式：按「短名!」前缀再匹配一层。
        const QString needle = low + QStringLiteral("!");
        for (auto it = index.constBegin(); it != index.constEnd(); ++it) {
            if (it.key().startsWith(needle)) {
                return true;
            }
        }
        return false;
    }
    return true;  // 既无快捷方式也无 AUMID：没有可验证的来源，保留
}

}  // namespace

namespace {

// 内置应用表；目录对外 = 这张表 + setCustomApps 灌进来的自定义应用。
QVector<AppEntry> buildBuiltinCatalog() {
    return QVector<AppEntry>{
        {QStringLiteral("browser"), QStringLiteral("浏览器"),
         {QStringLiteral("浏览器"), QStringLiteral("默认浏览器"),
          QStringLiteral("网页"), QStringLiteral("browser")},
         {}, {}},
        {QStringLiteral("chrome"), QStringLiteral("Chrome"),
         {QStringLiteral("chrome"), QStringLiteral("谷歌浏览器"),
          QStringLiteral("谷歌")},
         {QStringLiteral("Google Chrome")}, {}},
        {QStringLiteral("edge"), QStringLiteral("Edge"),
         {QStringLiteral("edge"), QStringLiteral("微软浏览器")},
         {QStringLiteral("Microsoft Edge")}, {}},
        {QStringLiteral("qoder"), QStringLiteral("Qoder"),
         {QStringLiteral("qoder"), QStringLiteral("coder")},
         {QStringLiteral("Qoder")}, QStringLiteral("com.qoder.app")},
        {QStringLiteral("qodercn"), QStringLiteral("Qoder CN"),
         {QStringLiteral("qoder cn"), QStringLiteral("qodercn"),
          QStringLiteral("coder cn"), QStringLiteral("codercn"),
          QStringLiteral("qoder 中国版"), QStringLiteral("qoder 中文版")},
         {QStringLiteral("Qoder CN")}, QStringLiteral("com.qodercn.app")},
        // WorkBuddy AI 排在旧版前面：aliasMatches 的前缀容错里
        // 「workbuddy」是「workbuddyai」的前缀，AI 在前才不会被旧版抢走。
        {QStringLiteral("workbuddyai"), QStringLiteral("WorkBuddy AI"),
         {QStringLiteral("workbuddyai"), QStringLiteral("workbuddy ai"),
          QStringLiteral("ai工作伙伴"), QStringLiteral("工作伙伴ai")},
         {QStringLiteral("WorkBuddy AI")}, {}},
        {QStringLiteral("workbuddy"), QStringLiteral("WorkBuddy"),
         {QStringLiteral("workbuddy"), QStringLiteral("work buddy"),
          QStringLiteral("工作伙伴")},
         {QStringLiteral("WorkBuddy")}, QStringLiteral("WorkBuddy.WorkBuddy")},
        {QStringLiteral("deepseek"), QStringLiteral("DeepSeek"),
         {QStringLiteral("deepseek"), QStringLiteral("deep seek"),
          QStringLiteral("深度求索"), QStringLiteral("深度搜索")},
         {QStringLiteral("DeepSeek Harness")},
         QStringLiteral("com.deepseek.harness")},
        {QStringLiteral("codex"), QStringLiteral("Codex"),
         {QStringLiteral("codex"), QStringLiteral("chatgpt"),
          QStringLiteral("chat gpt"), QStringLiteral("gpt"),
          QStringLiteral("openai")},
         {}, QStringLiteral("OpenAI.Codex_2p2nqsd0c76g0!App")},
        {QStringLiteral("zcode"), QStringLiteral("ZCode"),
         {QStringLiteral("zcode"), QStringLiteral("z code")},
         {QStringLiteral("ZCode")}, QStringLiteral("dev.zcode.app")},
        {QStringLiteral("jianying"), QStringLiteral("剪映"),
         {QStringLiteral("剪映"), QStringLiteral("剪映专业版"),
          QStringLiteral("jianying"), QStringLiteral("jianyingpro")},
         {QStringLiteral("剪映专业版")},
         QStringLiteral("Bytedance.JianyingPro")},
        // Adobe 系列按圈内的缩写说（PS / PR / AI）；快捷方式名不带版本号，
        // 让 resolve 按前缀去对「Adobe Photoshop 2026」这类实际名字。
        {QStringLiteral("photoshop"), QStringLiteral("Photoshop"),
         {QStringLiteral("photoshop"), QStringLiteral("ps"),
          QStringLiteral("adobe photoshop")},
         {QStringLiteral("Adobe Photoshop")}, {}},
        {QStringLiteral("premiere"), QStringLiteral("Premiere Pro"),
         {QStringLiteral("premiere"), QStringLiteral("premiere pro"),
          QStringLiteral("pr")},
         {QStringLiteral("Adobe Premiere Pro")}, {}},
        {QStringLiteral("illustrator"), QStringLiteral("Illustrator"),
         {QStringLiteral("illustrator"), QStringLiteral("ai")},
         {QStringLiteral("Adobe Illustrator")}, {}},
        {QStringLiteral("opensquilla"), QStringLiteral("OpenSquilla"),
         {QStringLiteral("opensquilla"), QStringLiteral("squilla"),
          QStringLiteral("open squilla")},
         {QStringLiteral("OpenSquilla")}, {}},
    };
}

}  // namespace

QVector<AppEntry> g_customApps;
QSet<QString> g_hiddenApps;
bool g_catalogDirty = true;
// 应用页可见表的独立失效位：不能用 g_catalogDirty，因为
// appPageCatalog() 内部会调 catalog()，后者把它清成 false。
bool g_appPageDirty = true;

QVector<AppEntry> AppLauncher::parseCustomApps(const QJsonArray &raw) {
    QVector<AppEntry> apps;
    for (const QJsonValue &value : raw) {
        const QJsonObject obj = value.toObject();
        const QString name = obj.value("name").toString().trimmed();
        const QString path = obj.value("path").toString().trimmed();
        if (name.isEmpty() || path.isEmpty()) {
            continue;
        }
        AppEntry entry;
        QString slug;
        for (const QChar ch : name) {
            slug.append(ch.isLetterOrNumber() ? ch.toLower()
                                              : QLatin1Char('_'));
        }
        entry.id = QStringLiteral("custom:") + slug;
        entry.name = name;
        entry.customPath = path;
        for (const QJsonValue &alias : obj.value("aliases").toArray()) {
            const QString text = alias.toString().trimmed();
            if (!text.isEmpty()) {
                entry.aliases << text;
            }
        }
        apps.append(entry);
    }
    return apps;
}

void AppLauncher::setCustomApps(const QVector<AppEntry> &apps) {
    g_customApps = apps;
    g_catalogDirty = true;
    g_appPageDirty = true;
}

QStringList AppLauncher::parseHiddenApps(const QJsonArray &raw) {
    QStringList out;
    for (const QJsonValue &value : raw) {
        QString id;
        if (value.isString()) {
            id = value.toString().trimmed();
        } else if (value.isObject()) {
            id = value.toObject().value(QStringLiteral("id")).toString().trimmed();
        }
        if (!id.isEmpty() && !out.contains(id)) {
            out << id;
        }
    }
    return out;
}

void AppLauncher::setHiddenApps(const QStringList &ids) {
    g_hiddenApps.clear();
    for (const QString &raw : ids) {
        const QString id = raw.trimmed();
        if (!id.isEmpty()) {
            g_hiddenApps.insert(id);
        }
    }
    g_appPageDirty = true;
}

QStringList AppLauncher::hiddenApps() {
    QStringList out;
    for (const QString &id : g_hiddenApps) {
        out << id;
    }
    std::sort(out.begin(), out.end());
    return out;
}

QStringList AppLauncher::sourceRoots(const QString &source) {
    const QString key = source.trimmed().toLower();
    if (key == QStringLiteral("startmenu")) {
        return startMenuRoots();
    }
    if (key == QStringLiteral("desktop")) {
        return desktopRoots();
    }
    return {};
}

QVector<AppSourceItem> AppLauncher::sourceItems(const QString &source,
                                               const QStringList &roots) {
    const QString key = source.trimmed().toLower();
    QStringList dirs = roots;
    QStringList filters;
    bool recursive = false;
    if (key == QStringLiteral("startmenu")) {
        if (dirs.isEmpty()) {
            dirs = startMenuRoots();
        }
        filters << QStringLiteral("*.lnk") << QStringLiteral("*.url");
        recursive = true;
    } else if (key == QStringLiteral("desktop")) {
        if (dirs.isEmpty()) {
            dirs = desktopRoots();
        }
        filters << QStringLiteral("*.lnk") << QStringLiteral("*.url")
                << QStringLiteral("*.exe") << QStringLiteral("*.bat")
                << QStringLiteral("*.cmd");
        recursive = false;
    } else {
        return {};
    }
    QStringList seen;
    QVector<AppSourceItem> out;
    for (const QString &dir : dirs) {
        if (dir.trimmed().isEmpty()) {
            continue;
        }
        QDirIterator it(dir, filters, QDir::Files,
                        recursive ? QDirIterator::Subdirectories
                                  : QDirIterator::NoIteratorFlags);
        while (it.hasNext()) {
            const QString path = it.next();
            const QFileInfo fi(path);
            if (!fi.exists()) {
                continue;
            }
            const QString name = fi.completeBaseName().trimmed();
            if (name.isEmpty() ||
                looksLikeUninstall(AppLauncher::normalize(name))) {
                continue;
            }
            // 统一用 Windows 原生分隔符：展示和自动填进路径框时别一个是 C:/、
            // 一个是 C:\（用户在弹层里看到的路径要跟资源管理器一致）。
            const QString abs = QDir::toNativeSeparators(fi.absoluteFilePath());
            const QString dedupe = abs.toLower();
            if (seen.contains(dedupe)) {
                continue;
            }
            seen << dedupe;
            // 同名快捷方式（如两条 7-Zip File Manager）靠所在子目录区分；
            // 根目录下的直接标来源（开始菜单 / 桌面）。
            const QString relDir = QDir(QDir::toNativeSeparators(dir))
                                       .relativeFilePath(
                                           QDir::toNativeSeparators(fi.absolutePath()));
            QString folder = (relDir == QStringLiteral(".") || relDir.isEmpty())
                                 ? QString()
                                 : relDir;
            if (folder.isEmpty()) {
                folder = key == QStringLiteral("startmenu")
                             ? QString::fromUtf8("开始菜单")
                             : QString::fromUtf8("桌面");
            }
            out.append(AppSourceItem{name, abs, folder});
        }
    }
    std::sort(out.begin(), out.end(),
              [](const AppSourceItem &a, const AppSourceItem &b) {
                  const int byName =
                      QString::compare(a.name, b.name, Qt::CaseInsensitive);
                  if (byName != 0) {
                      return byName < 0;
                  }
                  const int byFolder =
                      QString::compare(a.folder, b.folder, Qt::CaseInsensitive);
                  if (byFolder != 0) {
                      return byFolder < 0;
                  }
                  return QString::compare(a.path, b.path,
                                          Qt::CaseInsensitive) < 0;
              });
    return out;
}

// 目录 = 内置表 + 自定义，不过滤。它是**身份表**：语音识别
// matchVoice、预设下拉 Presets::appKinds、自定义应用都读它。
// 「哪些要显示在应用页」是另一层（appPageCatalog）：在这里过滤会让
// “哪些应用能被语音叫出来”变成本机装了什么决定。（2026-11-22：
// 那个改动直接加在 catalog() 上，app_launcher_test 9 条断言因此失败。）
const QVector<AppEntry> &AppLauncher::catalog() {
    static const QVector<AppEntry> builtin = buildBuiltinCatalog();
    static QVector<AppEntry> merged;
    if (g_catalogDirty) {
        merged = builtin;
        merged += g_customApps;
        g_catalogDirty = false;
    }
    return merged;
}

// 应用页专用：已卸载的内置应用不显示（用户 2026-11-22）。
// 只给应用页列表用，不影响语音识别 / 预设 / 自定义应用。
// 自定义应用一律保留（用户自己加的，路径短暂不存在也要能看到去改）。
const QVector<AppEntry> &AppLauncher::appPageCatalog() {
    static QVector<AppEntry> visible;
    if (!g_appPageDirty) {
        return visible;
    }
    buildAppsIndex();
    const QHash<QString, bool> &index = appsIndexRef();
    visible.clear();
    for (const AppEntry &entry : catalog()) {
        if (g_hiddenApps.contains(entry.id)) {
            continue;
        }
        // 「浏览器」是语音/按键打开默认浏览器的功能项，不是独立图标：应用页
        // 不再显示它的卡片（Chrome/Edge 等已在这里），catalog 身份表照旧保留。
        if (entry.id == QStringLiteral("browser")) {
            continue;
        }
        if (entry.customPath.isEmpty()) {
            bool present = entryPresent(entry, index);
            if (!present && !index.isEmpty() && !entry.aumid.isEmpty()) {
                // 内置表的 aumid 多是短形式（com.qoder.app / WorkBuddy.WorkBuddy），
                // 注册表键是带包全名的「<键>!App」：段匹配再兜一层。
                const QString needle =
                    entry.aumid.toLower() + QStringLiteral("!");
                for (auto it = index.constBegin(); it != index.constEnd();
                     ++it) {
                    if (it.key().startsWith(needle)) {
                        present = true;
                        break;
                    }
                }
            }
            if (!present) {
                continue;
            }
        }
        visible.append(entry);
    }
    g_appPageDirty = false;
    return visible;
}

QStringList AppLauncher::appIds() {
    QStringList ids;
    for (const AppEntry &entry : catalog()) {
        ids << entry.id;
    }
    return ids;
}

const AppEntry *AppLauncher::findApp(const QString &id) {
    for (const AppEntry &entry : catalog()) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

QString AppLauncher::nameOf(const QString &id) {
    const AppEntry *entry = findApp(id);
    return entry != nullptr ? entry->name : id;
}

AppTarget AppLauncher::resolve(const AppEntry &entry) {
    AppTarget target;
    if (!entry.customPath.isEmpty()) {
        // 自定义应用：路径指向 exe/lnk/文件夹/URL，一律交给 ShellExecute。
        const bool isUrl = entry.customPath.contains(QStringLiteral("://"));
        if (!isUrl && !QFileInfo::exists(entry.customPath)) {
            return target;  // 文件没了：按「没装」显示
        }
        target.found = true;
        target.kind = isUrl ? QStringLiteral("url") : QStringLiteral("shortcut");
        target.target = entry.customPath;
        target.detail = QStringLiteral("自定义");
        return target;
    }
    if (entry.id == QStringLiteral("browser")) {
        const QString exe = defaultBrowserExe();
        target.found = true;
        if (!exe.isEmpty()) {
            target.kind = QStringLiteral("exe");
            target.target = exe;
            target.detail = QStringLiteral("系统默认浏览器 · ") +
                            QFileInfo(exe).fileName();
        } else {
            target.kind = QStringLiteral("url");
            target.target = QStringLiteral("https://www.bing.com");
            target.detail = QStringLiteral("系统默认浏览器");
        }
        return target;
    }
    for (const QString &name : entry.shortcuts) {
        const QString flat = normalize(name);
        QString path = shortcutPath(flat);
        if (path.isEmpty()) {
            path = shortcutPathByPrefix(flat);
        }
        if (!path.isEmpty()) {
            target.found = true;
            target.kind = QStringLiteral("shortcut");
            target.target = path;
            target.detail = shortcutDetail(path);
            return target;
        }
    }
    // AUMID 兜底：目录过滤（catalog）已经确认包还装着——短形式
    // （com.qoder.app / WorkBuddy.WorkBuddy）与带版本号全名都支持。
    if (!entry.aumid.isEmpty()) {
        target.found = true;
        target.kind = QStringLiteral("aumid");
        target.target = entry.aumid;
        target.detail = QStringLiteral("Windows 应用");
    }
    return target;
}

AppTarget AppLauncher::resolve(const QString &id) {
    const AppEntry *entry = findApp(id);
    return entry != nullptr ? resolve(*entry) : AppTarget{};
}

QString AppLauncher::appIdForExe(const QString &exe) {
    if (exe.isEmpty()) {
        return QString();
    }
    QString base = QFileInfo(exe).completeBaseName();
    // key 统一去空格：「DeepSeek Harness.exe」的 basename 带空格，而开始菜单名
    // 也带空格、id 又不带——不归一化就永远对不上（2026-11-19 用户问
    // 「OpenSquilla/DSH 这些不能自动拉起？」，DSH 就是栽在这）。
    QString key = base.toLower();
    key.remove(QLatin1Char(' '));
    const QVector<AppEntry> &all = catalog();
    // 自定义应用先看：用户自己加的 exe 最可能就是他要的那个。
    for (const AppEntry &e : all) {
        if (e.customPath.isEmpty()) {
            continue;
        }
        QString cbase = QFileInfo(e.customPath).completeBaseName().toLower();
        cbase.remove(QLatin1Char(' '));
        if (!cbase.isEmpty() && cbase == key) {
            return e.id;
        }
    }
    for (const AppEntry &e : all) {
        QString id = e.id.toLower();
        id.remove(QLatin1Char(' '));
        if (id == key) {
            return e.id;
        }
        // 显示名也认（「DeepSeek Harness」→ deepseek），别名兜最后。
        QString name = e.name.toLower();
        name.remove(QLatin1Char(' '));
        if (name == key) {
            return e.id;
        }
        for (const QString &shortcut : e.shortcuts) {
            QString flat = shortcut.toLower();
            flat.remove(QLatin1Char(' '));
            if (flat == key) {
                return e.id;
            }
        }
    }
    return QString();
}

bool AppLauncher::launch(const QString &id, QString *error) {
    const AppEntry *entry = findApp(id);
    if (entry == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("不认识的应用：") + id;
        }
        return false;
    }
    const AppTarget target = resolve(*entry);
    if (!target.found) {
        if (error != nullptr) {
            *error = QStringLiteral("这台电脑上没装 ") + entry->name;
        }
        return false;
    }
    return launchTarget(target, error);
}

AppVoiceMatch AppLauncher::matchVoice(const QString &text) {
    AppVoiceMatch match;
    QString flat = normalize(text);
    for (const QString &filler : kFillers) {
        flat.replace(filler, QString());
    }
    QString verb;
    for (const QString &candidate : kVerbs) {
        if (flat.startsWith(candidate)) {
            verb = candidate;
            break;
        }
    }
    if (verb.isEmpty()) {
        return match;
    }
    const QString want = flat.mid(verb.size());
    if (want.isEmpty()) {
        return match;
    }

    auto take = [&match](const AppEntry &entry) {
        match.matched = true;
        match.builtin = true;
        match.appId = entry.id;
        match.name = entry.name;
        match.target = resolve(entry);
        match.resolved = match.target.found;
        return match;
    };

    for (const AppEntry &entry : catalog()) {
        for (const QString &alias : entry.aliases) {
            if (normalize(alias) == want) {
                return take(entry);
            }
        }
    }

    // 内置表之外，开始菜单里的应用按名字原样打开（「打开 WorkBuddy AI」）。
    if (want.size() >= 2) {
        const QString path = shortcutPath(want);
        if (!path.isEmpty()) {
            match.matched = true;
            match.resolved = true;
            match.name = QFileInfo(path).completeBaseName();
            match.target = {true, QStringLiteral("shortcut"), path,
                            shortcutDetail(path)};
            return match;
        }
    }

    // 最后才容错：英文名被识别成 "coder c" 这种带尾巴的说法。
    for (const AppEntry &entry : catalog()) {
        for (const QString &alias : entry.aliases) {
            if (aliasMatches(want, normalize(alias))) {
                return take(entry);
            }
        }
    }

    // 全都没对上：识别引擎把名字听岔了——英文整个走样（"WOKBER"、
    // "DIP SCK"、"WRK八点"），中文出别字（「剪映」→「简验 / 剪易 / 剪印」）。
    // 按「原样 / 声母骨架 / 全拼骨架」三种口径，在内置表 + 开始菜单全部
    // 快捷方式里找最接近的；分数要够高还要明显甩开第二名，普通口述才不
    // 会被误当成启动指令。名字的声母骨架只是这句话开头时反而不认——那是
    // 「打开剪映专业版设置」这种说完名字接着说话的口述。
    if (want.size() >= 2) {
        // 「打开 coder 设置 / zcode设置」：话里的英文字母段和某个应用名
        // 一模一样 → 说完名字接着说话的口述，整个模糊档直接放弃。
        QString current;
        bool exactRun = false;
        for (const QChar ch : want + QChar(0x2E80)) {
            if (ch.unicode() < 128 && ch.isLetterOrNumber()) {
                current.append(ch);
                continue;
            }
            if (current.size() >= 2) {
                for (const AppEntry &entry : catalog()) {
                    for (const QString &alias : entry.aliases) {
                        if (normalize(alias) == current) {
                            exactRun = true;
                            break;
                        }
                    }
                    if (exactRun) {
                        break;
                    }
                }
                if (!exactRun) {
                    QMutexLocker locker(&g_cacheMutex);
                    if (!g_shortcutsBuilt) {
                        buildShortcutCache();
                    }
                    exactRun = g_shortcuts.contains(current);
                }
            }
            if (exactRun) {
                break;
            }
            current.clear();
        }
        if (!exactRun) {
            const QString wantBones = initialBones(want);
            const AppEntry *bestEntry = nullptr;
            QString bestLink;
            double bestScore = 0.0;
            double secondScore = 0.0;
            auto offer = [&](double score, const AppEntry *entry,
                             const QString &link) {
                if (score <= 0.0) {
                    return;
                }
                if (qEnvironmentVariableIsSet("AGENTRMC_FUZZY_DEBUG")) {
                    std::fprintf(stderr,
                                 "[fuzzy] %.4f  %s (best %.4f 2nd %.4f)\n",
                                 score,
                                 entry != nullptr
                                     ? entry->id.toUtf8().constData()
                                     : link.toUtf8().constData(),
                                 bestScore, secondScore);
                }
                if (score > bestScore) {
                    secondScore = bestScore;
                    bestScore = score;
                    bestEntry = entry;
                    bestLink = link;
                } else if (score > secondScore) {
                    secondScore = score;
                }
            };
            for (const AppEntry &entry : catalog()) {
                // WorkBuddy 与 WorkBuddy AI 的声母骨架完全一样（wrkbd），
                // 两个条目同分参赛会把第二名 margin 吃光，「WOKBER」这类
                // 听岔救回就全废了。模糊档只让旧版条目代表这一族出场；
                // 只装 AI 时由 resolve 的前缀兜底开到 WorkBuddy AI 的 lnk。
                if (entry.id == QStringLiteral("workbuddyai")) {
                    continue;
                }
                double score = 0.0;
                for (const QString &alias : entry.aliases) {
                    const QString flat = normalize(alias);
                    if (!wantBones.isEmpty()) {
                        const QString aliasBones = initialBones(flat);
                        if (aliasBones.size() < wantBones.size() &&
                            wantBones.startsWith(aliasBones)) {
                            // 名字的声母骨架只是这句话开头（「打开剪映
                            // 专业版设置」）：口述，这个应用不参与模糊。
                            score = 0.0;
                            break;
                        }
                    }
                    score = std::max(score, aliasScore(want, flat));
                }
                offer(score, &entry, QString());
            }
            {
                // 开始菜单里的应用同样容错：「逗包」也能开「豆包」。
                // 名字里含内置别名的（WorkBuddy AI.lnk、DeepSeek Harness…）
                // 是内置应用自己的快捷方式，跳过——不然和内置表打平分，
                // 第二名margin会被吃光。
                QStringList builtinFlats;
                for (const AppEntry &entry : catalog()) {
                    for (const QString &alias : entry.aliases) {
                        builtinFlats.append(normalize(alias));
                    }
                }
                QMutexLocker locker(&g_cacheMutex);
                if (!g_shortcutsBuilt) {
                    buildShortcutCache();
                }
                for (auto it = g_shortcuts.constBegin();
                     it != g_shortcuts.constEnd(); ++it) {
                    const QString &flat = it.key();
                    bool isBuiltin = false;
                    for (const QString &aliasFlat : builtinFlats) {
                        if (flat.contains(aliasFlat)) {
                            isBuiltin = true;
                            break;
                        }
                    }
                    if (isBuiltin) {
                        continue;
                    }
                    if (!wantBones.isEmpty()) {
                        const QString linkBones = initialBones(flat);
                        if (linkBones.size() < wantBones.size() &&
                            wantBones.startsWith(linkBones)) {
                            continue;
                        }
                    }
                    offer(aliasScore(want, flat), nullptr, it.value());
                }
            }
            if (bestScore >= kFuzzyMinScore - kScoreEpsilon &&
                bestScore - secondScore >= kFuzzyMargin - kScoreEpsilon) {
                if (bestEntry != nullptr) {
                    return take(*bestEntry);
                }
                match.matched = true;
                match.resolved = true;
                match.name = QFileInfo(bestLink).completeBaseName();
                match.target = {true, QStringLiteral("shortcut"), bestLink,
                                shortcutDetail(bestLink)};
                return match;
            }
        }
    }
    return match;
}

AppLaunchResult AppLauncher::runVoice(const QString &text) {
    const AppVoiceMatch match = matchVoice(text);
    AppLaunchResult result;
    result.matched = match.matched;
    result.appId = match.appId;
    result.name = match.name;
    if (!match.matched) {
        return result;
    }
    if (!match.resolved) {
        result.error = QStringLiteral("这台电脑上没装 ") + match.name;
        return result;
    }
    result.ok = launchTarget(match.target, &result.error);
    return result;
}

void AppLauncher::refreshCache() {
    {
        QMutexLocker locker(&g_cacheMutex);
        g_shortcutsBuilt = false;
        g_shortcuts.clear();
    }
    invalidateAppsIndex();
    g_catalogDirty = true;
    g_appPageDirty = true;
}

QString AppLauncher::normalize(const QString &text) {
    QString flat;
    flat.reserve(text.size());
    for (const QChar ch : text) {
        if (ch.isSpace() || ch.isPunct()) {
            continue;
        }
        flat.append(ch.toLower());
    }
    return flat;
}
