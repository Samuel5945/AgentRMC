#pragma once

#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QPixmap>
#include <QString>

namespace ShellIcon {

// 普通文件图标（exe / .lnk / .ico）：.lnk 走 IShellLink 取其 IconLocation（或目标程序）
// 的原始图标，不带快捷方式小箭头；其余走 SHCreateItemFromParsingName + GetImage。
inline QIcon fromPath(const QString &path);

// 商店应用图标（AUMID，如 OpenAI.Codex_xxx!App）：先查内存缓存，
// 再试枚举匹配；拿不到返回空 QIcon。
inline QIcon fromAumid(const QString &aumid);

}  // namespace ShellIcon

// —— 实现（头文件内联，Qt Widgets 与 Core-only 测试两种形态共用）——

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>  // IShellItem / IShellItemImageFactory
#include <shlobj.h>    // BHID_EnumItems
#include <shellapi.h>
#include <objbase.h>
#include <objidl.h>    // IPersistFile

#include <vector>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>

namespace shell_icon_detail {

// 桌面卡片 40px / 手机页图标 50px（高 DPI 屏）都要清晰：直接向 Shell 要 128px，
// 用的时候再按需缩放（QIcon 自己挑/缩）。
inline constexpr SIZE kIconSize = {128, 128};

// thread_local 包在函数里：inline 变量要 C++17 且跨 TU 单例，函数静态更稳。
inline void ensureComOnThread() {
    thread_local bool done = false;
    if (done) {
        return;
    }
    done = true;
    // RPC_E_CHANGED_MODE（线程已被别处做成 MTA）不算致命，shell 接口照样能用。
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
}

inline QString lastSegment(const QString &aumid) {
    const int bang = aumid.indexOf(QLatin1Char('!'));
    return bang > 0 ? aumid.left(bang) : aumid;
}

// AUMID 家族前缀：剥掉版本号 _<digits>.<digits>.<digits>.<digits>。
// OpenAI.Codex_26.1117.3838.0_x64__2p2nqsd0c76g0 → OpenAI.Codex
inline QString familyPrefix(const QString &aumid) {
    QString seg = lastSegment(aumid);
    static const QRegularExpression version(
        QStringLiteral("_\\d+\\.\\d+\\.\\d+\\.\\d+$"));
    seg.remove(version);
    return seg;
}

// Shell 解析路径 + IShellItemImageFactory 取位图 → QIcon。
inline HBITMAP getBitmapForPath(const QString &path) {
    ensureComOnThread();
    IShellItem *item = nullptr;
    const HRESULT hr = SHCreateItemFromParsingName(
        reinterpret_cast<LPCWSTR>(path.utf16()), nullptr, IID_PPV_ARGS(&item));
    if (FAILED(hr) || item == nullptr) {
        return nullptr;
    }
    HBITMAP hbm = nullptr;
    IShellItemImageFactory *factory = nullptr;
    if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&factory))) &&
        factory != nullptr) {
        factory->GetImage(kIconSize, SIIGBF_RESIZETOFIT, &hbm);
        factory->Release();
    }
    item->Release();
    return hbm;
}

inline QIcon iconFromBitmap(HBITMAP hbm) {
    if (hbm == nullptr) {
        return {};
    }
    BITMAP bmp{};
    if (GetObjectW(hbm, sizeof(bmp), &bmp) == 0 || bmp.bmWidth <= 0 ||
        bmp.bmHeight <= 0) {
        DeleteObject(hbm);
        return {};
    }
    const int w = bmp.bmWidth;
    const int h = bmp.bmHeight;
    // 用 GetDIBits 并给负 biHeight 请求顶向下行序：BITMAP.bmHeight 恒为正，看不出
    // 源 DIB 是自底向上还是自顶向下；直接包 bmBits 会把 bottom-up DIB 上下颠倒
    // （2026-01-01 手机页豆包图标倒置根因）。统一解成 32 位 BGRA，24 位 alpha=0 也
    // 由下面的全透明兜底按不透明处理。
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    std::vector<uchar> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    HDC dc = GetDC(nullptr);
    const int got = GetDIBits(dc, hbm, 0, static_cast<UINT>(h), buf.data(), &bmi,
                              DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    DeleteObject(hbm);
    if (got == 0) {
        return {};
    }
    QImage img(buf.data(), w, h, w * 4, QImage::Format_ARGB32);
    img = img.copy();
    if (img.isNull()) {
        return {};
    }
    // 全透明兜底：32 位 DIB 的 alpha 可能整个是 0（图标画进了 RGB，
    // alpha 没人填），这种位图按不透明处理，否则 QIcon 会把它当空图。
    if (img.hasAlphaChannel()) {
        bool anyOpaque = false;
        for (int y = 0; y < img.height() && !anyOpaque; ++y) {
            const uchar *line = img.constScanLine(y);
            for (int x = 0; x < img.width(); ++x) {
                if (line[x * 4 + 3] > 128) {
                    anyOpaque = true;
                    break;
                }
            }
        }
        if (!anyOpaque) {
            img = img.convertToFormat(QImage::Format_RGB32);
        }
    }
    return QIcon(QPixmap::fromImage(img));
}

// 从 .ico / .exe / .dll 直接抽原始 HICON：不经过 shell 图标叠加，所以没有小箭头。
inline HICON extractIconFromFile(const QString &file, int iconIndex) {
    if (file.isEmpty()) {
        return nullptr;
    }
    const LPCWSTR wpath = reinterpret_cast<LPCWSTR>(file.utf16());
    HICON hicon = nullptr;
    const UINT got = PrivateExtractIconsW(wpath, iconIndex, kIconSize.cx,
                                          kIconSize.cy, &hicon, nullptr, 1, 0);
    if (got == 0 || hicon == nullptr) {
        if (hicon != nullptr) {
            DestroyIcon(hicon);
            hicon = nullptr;
        }
        HICON hLarge = nullptr;
        if (ExtractIconExW(wpath, iconIndex, &hLarge, nullptr, 1) > 0) {
            hicon = hLarge;
        }
    }
    return hicon;
}

// QImage::fromHICON 走 Qt 自己的 GetIconInfo/GetDIBits 解码，方向与 alpha 都正确；
// 拷贝完成后 HICON 由我们负责销毁。
inline QIcon iconFromHicon(HICON hicon) {
    if (hicon == nullptr) {
        return {};
    }
    QImage img = QImage::fromHICON(hicon);
    DestroyIcon(hicon);
    if (img.isNull()) {
        return {};
    }
    return QIcon(QPixmap::fromImage(img));
}

// .lnk 快捷方式：优先按 IconLocation 抽（保留用户自定义 .ico 图标包），没有图标
// 位置时按目标路径抽（目标是 exe 不带箭头）；多退一层嵌套 .lnk。
inline QIcon fromShortcutLnk(const QString &path, int depth = 0) {
    ensureComOnThread();
    IShellLinkW *sl = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&sl))) || sl == nullptr) {
        return {};
    }
    bool loaded = false;
    IPersistFile *pf = nullptr;
    if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf))) && pf != nullptr) {
        loaded = SUCCEEDED(pf->Load(reinterpret_cast<LPCOLESTR>(path.utf16()),
                                    STGM_READ));
        pf->Release();
    }
    if (!loaded) {
        sl->Release();
        return {};
    }

    QIcon icon;
    wchar_t iconLoc[MAX_PATH] = {};
    int iconIdx = 0;
    if (SUCCEEDED(sl->GetIconLocation(iconLoc, MAX_PATH, &iconIdx)) &&
        iconLoc[0] != L'\0') {
        QString loc = QString::fromWCharArray(iconLoc);
        if (loc.contains(QLatin1Char('%'))) {
            wchar_t expanded[MAX_PATH] = {};
            if (ExpandEnvironmentStringsW(
                    reinterpret_cast<LPCWSTR>(loc.utf16()), expanded,
                    MAX_PATH) > 0) {
                loc = QString::fromWCharArray(expanded);
            }
        }
        if (QFileInfo::exists(loc)) {
            icon = iconFromHicon(extractIconFromFile(loc, iconIdx));
        }
    }

    if (icon.isNull()) {
        wchar_t targetPath[MAX_PATH] = {};
        QString target;
        if (SUCCEEDED(sl->GetPath(targetPath, MAX_PATH, nullptr, SLGP_RAWPATH)) &&
            targetPath[0] != L'\0') {
            target = QString::fromWCharArray(targetPath);
        }
        if (!target.isEmpty() && QFileInfo::exists(target)) {
            if (target.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive) &&
                depth < 2) {
                icon = fromShortcutLnk(target, depth + 1);
            } else if (!target.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive)) {
                icon = iconFromHicon(extractIconFromFile(target, 0));
                if (icon.isNull()) {
                    icon = iconFromBitmap(getBitmapForPath(target));
                }
            }
        }
    }
    sl->Release();
    return icon;
}

inline QMutex &cacheMutex() {
    static QMutex mutex;
    return mutex;
}

struct AppsFolderCache {
    QStringList names;                     // 枚举到的显示名（小写）
    QStringList urls;                      // 解析名（shell:AppsFolder\ 后可用段）
    bool enumerated = false;
    QHash<QString, QIcon> resolved;        // 小写解析键 → QIcon（空也记）
};

inline AppsFolderCache &cache() {
    static AppsFolderCache c;
    return c;
}

inline void enumerateAppsFolderLocked() {
    AppsFolderCache &c = cache();
    if (c.enumerated) {
        return;
    }
    c.enumerated = true;  // 只试一次，失败不重试（不拖住应用页刷新）
    IShellItem *root = nullptr;
    const HRESULT hrOpen = SHCreateItemFromParsingName(
        L"shell:AppsFolder", nullptr, IID_PPV_ARGS(&root));
    if (FAILED(hrOpen) || root == nullptr) {
        return;
    }
    IEnumShellItems *en = nullptr;
    const HRESULT hrEnum = root->BindToHandler(
        nullptr, BHID_EnumItems, IID_PPV_ARGS(&en));
    root->Release();
    if (FAILED(hrEnum) || en == nullptr) {
        return;
    }
    // 同时记下显示名（小写）和 child 的解析尝试线索：SIGDN 全格式。
    IShellItem *child = nullptr;
    while (en->Next(1, &child, nullptr) == S_OK && child != nullptr) {
        PWSTR name = nullptr;
        if (SUCCEEDED(child->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) &&
            name != nullptr) {
            c.names.append(QString::fromWCharArray(name).toLower());
            CoTaskMemFree(name);
        }
        name = nullptr;
        // SIGDN_DESKTOPABSOLUTEPARSING：AppsFolder child 给的是
        // 「shell:AppsFolder\{可解析段}」，取最后一段当解析键。
        if (SUCCEEDED(child->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING,
                                            &name)) &&
            name != nullptr) {
            QString url = QString::fromWCharArray(name);
            CoTaskMemFree(name);
            const int slash = url.lastIndexOf(QLatin1Char('\\'));
            if (slash >= 0 && slash < url.size() - 1) {
                c.urls.append(url.mid(slash + 1));
            }
        }
        child->Release();
        child = nullptr;
    }
    en->Release();
}

inline QIcon tryAppsFolderNameLocked(const QString &name) {
    AppsFolderCache &c = cache();
    const QString key = name.toLower();
    const auto hit = c.resolved.constFind(key);
    if (hit != c.resolved.constEnd()) {
        return hit.value();
    }
    QIcon icon;
    // ① 显示名解析：AppsFolder child 的 NORMALDISPLAY 名就是可解析段
    //    （探针实测：shell:AppsFolder\OpenSquilla → GetImage 成功）。
    // ② 整段 AUMID（含 !App）：部分包的注册激活名走这条路。
    for (int pass = 0; pass < 2 && icon.isNull(); ++pass) {
        QString candidate = name;
        const int slash = candidate.lastIndexOf(QLatin1Char('\\'));
        if (slash >= 0) {
            candidate = candidate.mid(slash + 1);
        }
        if (pass == 1 && !candidate.contains(QLatin1Char('!'))) {
            candidate += QStringLiteral("!App");
        }
        icon = iconFromBitmap(
            getBitmapForPath(QStringLiteral("shell:AppsFolder\\") + candidate));
    }
    c.resolved.insert(key, icon);  // 空结果也存，避免反复解析
    return icon;
}

}  // namespace shell_icon_detail

namespace ShellIcon {

inline QIcon fromPath(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QLatin1String("lnk")) {
        const QIcon sc = shell_icon_detail::fromShortcutLnk(path);
        if (!sc.isNull()) {
            return sc;
        }
    } else if (suffix == QLatin1String("ico")) {
        const QIcon ic = shell_icon_detail::iconFromHicon(
            shell_icon_detail::extractIconFromFile(path, 0));
        if (!ic.isNull()) {
            return ic;
        }
    }
    return shell_icon_detail::iconFromBitmap(
        shell_icon_detail::getBitmapForPath(path));
}

inline QIcon fromAumid(const QString &aumid) {
    if (aumid.isEmpty()) {
        return {};
    }
    using namespace shell_icon_detail;
    AppsFolderCache &c = cache();
    const QString full = lastSegment(aumid);       // PackageId!AppId
    const QString pkgId = full.section(QLatin1Char('!'), 0, 0);
    const QString family = familyPrefix(aumid);    // 去版本号：OpenAI.Codex
    QMutexLocker locker(&cacheMutex());
    enumerateAppsFolderLocked();
    // ① 解析名精确等于 AUMID 的 PackageId!AppId（child 的 URL 段常带 !）
    // ② 解析名以 PackageId 开头（OpenAI.Codex_26.1117...!App 命中
    //    PackageId=OpenAI.Codex_26.1117... 的整段）
    // ③ 显示名 / 家族前缀兜底。
    QStringList tries;
    tries << full << pkgId << family;
    for (const QString &want : tries) {
        if (want.isEmpty()) {
            continue;
        }
        const QString wantLow = want.toLower();
        for (const QString &u : c.urls) {
            const QString uLow = u.toLower();
            if (uLow == wantLow || uLow.startsWith(wantLow + QLatin1Char('!')) ||
                uLow.startsWith(wantLow + QLatin1Char('_'))) {
                const QIcon icon = tryAppsFolderNameLocked(u);
                if (!icon.isNull()) {
                    return icon;
                }
            }
        }
        // 显示名命中（Codex / ChatGPT 这类）
        for (const QString &name : c.names) {
            if (name == wantLow) {
                const QIcon icon = tryAppsFolderNameLocked(name);
                if (!icon.isNull()) {
                    return icon;
                }
            }
        }
    }
    // 家族前缀以显示名开头（OpenAI.Codex → Codex）
    const QString familyLow = family.toLower();
    for (const QString &name : c.names) {
        if (!name.isEmpty() && familyLow.startsWith(name)) {
            const QIcon icon = tryAppsFolderNameLocked(name);
            if (!icon.isNull()) {
                return icon;
            }
        }
    }
    return tryAppsFolderNameLocked(family);
}

}  // namespace ShellIcon
