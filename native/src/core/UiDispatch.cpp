#include "core/UiDispatch.h"

#include "core/AgentWindow.h"
#include "core/AppLauncher.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <uiautomation.h>

#include <QPoint>
#include <QRegularExpression>
#include <QTimer>

#include <cstring>
#include <string>
#include <vector>

namespace {

IUIAutomation *automation() {
    static IUIAutomation *ui = nullptr;
    static bool tried = false;
    if (tried) {
        return ui;
    }
    tried = true;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (init != S_OK && init != S_FALSE && init != RPC_E_CHANGED_MODE) {
        return nullptr;
    }
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&ui)))) {
        ui = nullptr;
    }
    return ui;
}

QString nameOf(IUIAutomationElement *el) {
    BSTR raw = nullptr;
    el->get_CurrentName(&raw);
    const QString out = raw != nullptr ? QString::fromWCharArray(raw) : QString();
    if (raw != nullptr) {
        SysFreeString(raw);
    }
    return out;
}

int typeOf(IUIAutomationElement *el) {
    VARIANT v{};
    VariantInit(&v);
    int out = 0;
    if (SUCCEEDED(el->GetCurrentPropertyValue(UIA_ControlTypePropertyId, &v)) &&
        v.vt == VT_I4) {
        out = int(v.lVal);
    }
    VariantClear(&v);
    return out;
}

QString valueOf(IUIAutomationElement *el) {
    VARIANT v{};
    VariantInit(&v);
    QString out;
    if (SUCCEEDED(el->GetCurrentPropertyValue(UIA_ValueValuePropertyId, &v)) &&
        v.vt == VT_BSTR && v.bstrVal != nullptr) {
        out = QString::fromWCharArray(v.bstrVal);
    }
    VariantClear(&v);
    return out;
}

struct Rel {
    long x = 0, y = 0, w = 0, h = 0;
};

struct Node {
    int type = 0;
    QString name;
    Rel rel;
    IUIAutomationElement *el = nullptr;
};

struct Snapshot {
    std::vector<Node> nodes;
    ~Snapshot() {
        for (Node &n : nodes) {
            if (n.el != nullptr) {
                n.el->Release();
            }
        }
    }
};

Snapshot snap(IUIAutomation *ui, HWND hwnd, const QPoint &origin) {
    Snapshot out;
    IUIAutomationElement *root = nullptr;
    if (FAILED(ui->ElementFromHandle(hwnd, &root)) || root == nullptr) {
        return out;
    }
    IUIAutomationCondition *cond = nullptr;
    if (FAILED(ui->CreateTrueCondition(&cond)) || cond == nullptr) {
        root->Release();
        return out;
    }
    IUIAutomationElementArray *arr = nullptr;
    const HRESULT hr = root->FindAll(TreeScope_Descendants, cond, &arr);
    cond->Release();
    root->Release();
    if (FAILED(hr) || arr == nullptr) {
        return out;
    }
    int count = 0;
    arr->get_Length(&count);
    for (int i = 0; i < count && i < 4000; ++i) {
        IUIAutomationElement *el = nullptr;
        if (FAILED(arr->GetElement(i, &el)) || el == nullptr) {
            continue;
        }
        Node n;
        n.el = el;
        n.type = typeOf(el);
        n.name = nameOf(el);
        tagRECT r{};
        el->get_CurrentBoundingRectangle(&r);
        n.rel = {r.left - origin.x(), r.top - origin.y(), r.right - r.left,
                 r.bottom - r.top};
        out.nodes.push_back(n);
    }
    arr->Release();
    return out;
}

bool wideEnough(const Node &n, LONG w) {
    return n.rel.w >= w;
}

void clickAt(const QPoint &p) {
    SetCursorPos(p.x(), p.y());
    mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
    mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
}

void pressEnter() {
    keybd_event(VK_RETURN, 0, 0, 0);
    keybd_event(VK_RETURN, 0, KEYEVENTF_KEYUP, 0);
}

void pressCtrlV() {
    keybd_event(VK_CONTROL, 0, 0, 0);
    keybd_event('V', 0, 0, 0);
    keybd_event('V', 0, KEYEVENTF_KEYUP, 0);
    keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
}


QString clipboardText() {
    if (!OpenClipboard(nullptr)) {
        return QString();
    }
    QString out;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h != nullptr) {
        const wchar_t *p = static_cast<const wchar_t *>(GlobalLock(h));
        if (p != nullptr) {
            out = QString::fromWCharArray(p);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

bool setClipboardText(const QString &text) {
    if (!OpenClipboard(nullptr)) {
        return false;
    }
    EmptyClipboard();
    const std::wstring wide = text.toStdWString();
    const SIZE_T bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (h != nullptr) {
        wchar_t *p = static_cast<wchar_t *>(GlobalLock(h));
        if (p != nullptr) {
            memcpy(p, wide.c_str(), bytes);
            GlobalUnlock(h);
            ok = SetClipboardData(CF_UNICODETEXT, h) != nullptr;
        }
        if (!ok) {
            GlobalFree(h);
        }
    }
    CloseClipboard();
    return ok;
}

}  // namespace

UiDispatch::UiDispatch(QObject *parent) : QObject(parent) {}

bool UiDispatch::supports(const QString &exe) {
    return exe.compare(QStringLiteral("WorkBuddy.exe"), Qt::CaseInsensitive) == 0 ||
           exe.compare(QStringLiteral("WorkBuddyAI.exe"), Qt::CaseInsensitive) == 0;
}

QString UiDispatch::cleanRowName(const QString &name) {
    static const QRegularExpression re(
        QStringLiteral("\\s+(刚刚|\\d+\\s*(分钟|小时|天|月)前|更多)$"));
    QString out = name;
    out.remove(re);
    return out.trimmed();
}

bool UiDispatch::rowMatches(const QString &rowName, const QString &title) {
    const QString row = cleanRowName(rowName);
    if (row.isEmpty() || title.isEmpty()) {
        return false;
    }
    if (row.compare(title, Qt::CaseInsensitive) == 0) {
        return true;
    }
    const int n = qMin(12, qMin(row.size(), title.size()));
    return row.left(n).compare(title.left(n), Qt::CaseInsensitive) == 0;
}

// 会话可能在宿主里被改过名：当前标题、改名前标题、首句都算候选，
// 任一命中就认（侧栏显示哪一个都点得到）。
bool UiDispatch::matchesAny(const QString &rowName) const {
    for (const QString &cand : titleCandidates()) {
        if (rowMatches(rowName, cand)) {
            return true;
        }
    }
    return false;
}

QStringList UiDispatch::titleCandidates() const {
    QStringList out;
    const auto add = [&out](const QString &t) {
        const QString s = t.trimmed();
        if (!s.isEmpty() && !out.contains(s)) {
            out.append(s);
        }
    };
    add(job_.title);
    add(job_.altTitle);
    for (const QString &h : job_.hints) {
        add(h);
    }
    return out;
}

void UiDispatch::start(const Job &job) {
    job_ = job;
    stage_ = 0;
    tries_ = 0;
    wakeTries_ = 0;
    launchTries_ = 0;
    scrolled_ = false;
    expandTries_ = 0;
    busy_ = true;
    hasSavedClipboard_ = false;
    QTimer::singleShot(0, this, [this] { step(); });
}

void UiDispatch::restoreClipboard() {
    if (hasSavedClipboard_) {
        setClipboardText(savedClipboard_);
        hasSavedClipboard_ = false;
    }
}

void UiDispatch::finishFail(const QString &reason, bool proof) {
    restoreClipboard();
    busy_ = false;
    if (proof) {
        emit proofFailed(job_.dispatchId, reason);
    } else {
        emit failed(job_.dispatchId, reason);
    }
}

void UiDispatch::step() {
    IUIAutomation *ui = automation();
    if (ui == nullptr) {
        finishFail(QStringLiteral("UIA 不可用"), false);
        return;
    }
    HWND hwnd = static_cast<HWND>(AgentWindow::mainWindow(job_.exe));
    if (hwnd == nullptr) {
        // 映像名兜底：同一宿主可能有 WorkBuddy.exe / WorkBuddyAI.exe 两个名字，
        // 会话记录里的 agentExe 和实际进程映像不一定一致。按标题再找一次，
        // 否则会误报「宿主窗口被隐藏」（进程明明在跑、主窗也可见）。
        hwnd = static_cast<HWND>(
            AgentWindow::mainWindowByTitle(AgentWindow::displayName(job_.exe)));
    }
    if (hwnd == nullptr) {
        // 宿主被收进托盘/隐藏时 mainWindow 命中不了（它要求 IsWindowVisible），
        // 但窗口还在 EnumWindows 列表里——先主动叫出来再重试，别一上来就报错：
        // 遥控场景下用户本来就是"不在电脑前"，不该让他手动去点宿主。
        if (wakeTries_ < 3 && AgentWindow::wake(job_.exe)) {
            ++wakeTries_;
            QTimer::singleShot(800, this, [this] { step(); });
            return;
        }
        // 窗口叫不出来：宿主多半压根没启动。这里复用**遥控器那套启动能力**
        // （按键映射「启动应用」→ AppLauncher::launch），别为同一件事再做第二套
        // 实现——用户 2026-11-19 就是问「遥控器不就有启动快捷键吗，怎么不统一」。
        // 冷启动 Electron 要几秒，按轮询等窗口出现（最多 8 轮 ≈ 12s）。
        if (launchTries_ < 8) {
            const QString appId = AppLauncher::appIdForExe(job_.exe);
            if (!appId.isEmpty()) {
                if (launchTries_ == 0) {
                    QString err;
                    if (!AppLauncher::launch(appId, &err)) {
                        finishFail(QStringLiteral("启动 %1 失败：%2")
                                       .arg(AgentWindow::displayName(job_.exe), err),
                                   false);
                        return;
                    }
                }
                ++launchTries_;
                QTimer::singleShot(1500, this, [this] { step(); });
                return;
            }
        }
        // 报错带诊断：枚举到几扇该进程的窗口、其中几扇可见。有了这两个数，
        // 「进程没开」「窗口被隐藏」「映像名对不上」一眼能分开——2026-11-19
        // 就是凭一句"被隐藏"分不清才来回折腾。
        finishFail(QStringLiteral("找不到宿主窗口（%1，%2），先把 %3 打开再派发")
                       .arg(job_.exe, AgentWindow::diagnose(job_.exe),
                            AgentWindow::displayName(job_.exe)),
                   false);
        return;
    }
    tagRECT wr{};
    GetWindowRect(hwnd, &wr);
    const QPoint origin(wr.left, wr.top);
    if ((wr.right - wr.left) < 500) {
        // 收进挂件：实测 deep link 能把主窗撑起来。
        const wchar_t *uri =
            job_.exe.compare(QStringLiteral("WorkBuddyAI.exe"),
                             Qt::CaseInsensitive) == 0
                ? L"workbuddy-ai://new-task"
                : L"workbuddy://new-task";
        ShellExecuteW(nullptr, L"open", uri, nullptr, nullptr, SW_SHOWNORMAL);
        if (++tries_ > 4) {
            finishFail(QStringLiteral("主窗唤醒失败（仍是挂件）"), false);
            return;
        }
        QTimer::singleShot(1200, this, [this] { step(); });
        return;
    }
    hwnd_ = hwnd;
    SetForegroundWindow(hwnd);
    Snapshot s = snap(ui, hwnd, origin);
    // Chromium 在被辅助技术查询且窗口在前台后才建全量树：树太薄就等一拍再扫，
    // 别拿空树去滚侧栏/点分组（实测空转三轮后误报找不到行）。
    int named = 0;
    for (const Node &n : s.nodes) {
        if (!n.name.isEmpty()) {
            ++named;
        }
    }
    if (named < 15) {
        if (++tries_ > 12) {
            finishFail(QStringLiteral("可访问性树没建起来（named=%1）").arg(named),
                       false);
            return;
        }
        QTimer::singleShot(400, this, [this] { step(); });
        return;
    }

    const auto rows = [&] {
        std::vector<const Node *> out;
        for (const Node &n : s.nodes) {
            if (n.type == UIA_ButtonControlTypeId && !n.name.isEmpty() &&
                n.rel.x >= 0 && n.rel.x < 600 && n.rel.y > 200 &&
                wideEnough(n, 300)) {
                out.push_back(&n);
            }
        }
        return out;
    };
    // 聊天区顶部那一条：标题节点可能很窄（重命名成「璃圆」这种两字名 ≈30px），
    // 宽门限会把它筛掉、只剩下面宽宽的消息正文（实测 got=消息首行）。
    struct HeadText {
        QString name;
        bool wide = false;
    };
    const auto headers = [&] {
        QVector<HeadText> out;
        for (const Node &n : s.nodes) {
            // 标题实测落在 rel y≈97（菜单栏 61px 之下），区域下界别卡 100；
            // 多轮会话停在底部时首句/最新气泡也会进这片区域，靠匹配区分。
            if (n.type == UIA_TextControlTypeId && !n.name.isEmpty() &&
                n.rel.x > 500 && n.rel.x < 1400 && n.rel.y > 60 &&
                n.rel.y < 300) {
                out.append({n.name, wideEnough(n, 150)});
            }
        }
        return out;
    };
    const auto edits = [&] {
        std::vector<const Node *> out;
        for (const Node &n : s.nodes) {
            if (n.type == UIA_EditControlTypeId && wideEnough(n, 200) &&
                n.rel.h >= 40) {
                out.push_back(&n);
            }
        }
        return out;
    };

    switch (stage_) {
    case 0: {
        const auto rs = rows();
        const Node *hit = nullptr;
        for (const Node *n : rs) {
            if (matchesAny(n->name)) {
                hit = n;
                break;
            }
        }
        if (hit != nullptr) {
            IUIAutomationInvokePattern *inv = nullptr;
            if (SUCCEEDED(hit->el->GetCurrentPatternAs(
                    UIA_InvokePatternId, IID_PPV_ARGS(&inv))) &&
                inv != nullptr) {
                inv->Invoke();
                inv->Release();
            } else {
                hit->el->SetFocus();
                pressEnter();
            }
            stage_ = 4;
            tries_ = 0;
            QTimer::singleShot(1200, this, [this] { step(); });
            return;
        }
        if (!scrolled_) {
            // 虚拟化侧栏：滚出视口的行整棵子树不存在，先滚顶。
            POINT save{};
            GetCursorPos(&save);
            SetCursorPos(origin.x() + 280, origin.y() + 500);
            mouse_event(MOUSEEVENTF_WHEEL, 0, 0, 720, 0);
            SetCursorPos(save.x, save.y);
            scrolled_ = true;
            QTimer::singleShot(700, this, [this] { step(); });
            return;
        }
        // 分组开关是 toggle：不知道当前展开还是折叠，点一次找一遍，再点回来
        // 找一遍（实测当前会话所在组默认展开，盲点会把它折叠掉）。
        if (expandTries_ < 2) {
            const Node *group = nullptr;
            for (const Node &n : s.nodes) {
                if (n.type == UIA_TextControlTypeId &&
                    n.rel.x >= 0 && n.rel.x < 600 && wideEnough(n, 40) &&
                    (n.name.startsWith(QStringLiteral("任务")) ||
                     (!job_.groupHint.isEmpty() &&
                      n.name.startsWith(job_.groupHint)))) {
                    group = &n;
                    if (n.name.startsWith(job_.groupHint)) {
                        break;
                    }
                }
            }
            expandTries_ += 1;
            if (group != nullptr) {
                POINT save{};
                GetCursorPos(&save);
                clickAt(QPoint(origin.x() + group->rel.x + group->rel.w / 2,
                               origin.y() + group->rel.y + group->rel.h / 2));
                SetCursorPos(save.x, save.y);
                QTimer::singleShot(700, this, [this] { step(); });
                return;
            }
        }
        if (++tries_ < 3) {
            QTimer::singleShot(700, this, [this] { step(); });
            return;
        }
        finishFail(QStringLiteral("侧栏找不到会话行：%1（可见行 %2）")
                       .arg(job_.title)
                       .arg(rs.size()),
                   false);
        return;
    }
    case 4: {
        const auto hs = headers();
        QString proofHit;
        for (const HeadText &h : hs) {
            if (h.wide) {
                if (matchesAny(h.name)) {
                    proofHit = h.name;
                    break;
                }
                continue;
            }
            // 窄节点（短标题）宽门限筛掉了，这里只在完全相等时认，避免把
            // 一两个字的正文碎片当成归属证明。
            const QString row = cleanRowName(h.name);
            for (const QString &cand : titleCandidates()) {
                if (row.compare(cand, Qt::CaseInsensitive) == 0) {
                    proofHit = h.name;
                    break;
                }
            }
            if (!proofHit.isEmpty()) {
                break;
            }
        }
        if (!proofHit.isEmpty()) {
            stage_ = 5;
            QTimer::singleShot(200, this, [this] { step(); });
            return;
        }
        if (++tries_ < 3) {
            QTimer::singleShot(800, this, [this] { step(); });
            return;
        }
        finishFail(QStringLiteral("聊天区标题读回不符（got=%1 want=%2），证明不了归属")
                       .arg(hs.isEmpty() ? QStringLiteral("空") : hs.value(0).name,
                            job_.title),
                   true);
        return;
    }
    case 5: {
        const auto es = edits();
        if (es.empty()) {
            finishFail(QStringLiteral("找不到输入框"), false);
            return;
        }
        if (FAILED(es.front()->el->SetFocus())) {
            finishFail(QStringLiteral("输入框聚焦失败"), false);
            return;
        }
        savedClipboard_ = clipboardText();
        hasSavedClipboard_ = true;
        if (!setClipboardText(job_.text)) {
            finishFail(QStringLiteral("剪贴板被占用，未发"), false);
            return;
        }
        pressCtrlV();
        stage_ = 6;
        QTimer::singleShot(500, this, [this] { step(); });
        return;
    }
    case 6: {
        const auto es = edits();
        if (es.empty() || !valueOf(es.front()->el).contains(job_.text)) {
            finishFail(QStringLiteral("粘贴读回失败，未发"), false);
            return;
        }
        pressEnter();
        stage_ = 7;
        QTimer::singleShot(300, this, [this] { step(); });
        return;
    }
    case 7:
    default:
        restoreClipboard();
        busy_ = false;
        emit sent(job_.dispatchId);
        return;
    }
}
