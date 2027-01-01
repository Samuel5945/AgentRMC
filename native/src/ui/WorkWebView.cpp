#include "ui/WorkWebView.h"

#include <QCoreApplication>
#include <QColor>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QResizeEvent>
#include <QShowEvent>
#include <QTimer>

#include <windows.h>

#include <objbase.h>

#include "WebView2.h"

namespace {

// 动态加载：工程不链接 WebView2Loader.lib，运行时把 loader 取进来。
// 路径可用 AGENTRMC_WV2_LOADER 覆盖；缺省按「从源码树里跑」的相对位置找。
HMODULE loadLoader() {
    const QByteArray fromEnv = qgetenv("AGENTRMC_WV2_LOADER");
    const QString appDir = QCoreApplication::applicationDirPath();
    QStringList candidates;
    if (!fromEnv.isEmpty()) {
        candidates << QString::fromLocal8Bit(fromEnv);
    }
    // 从 exe 往上找 .webview2-sdk：源码树里跑是 build/Release → build → native，
    // 写死层数会在换个构建目录后悄悄找不到。
    QDir dir(appDir);
    for (int up = 0; up < 4; ++up) {
        candidates << dir.absolutePath() + QStringLiteral(
                          "/.webview2-sdk/runtimes/win-x64/native/"
                          "WebView2Loader.dll")
                   << dir.absolutePath() + QStringLiteral(
                          "/.webview2-sdk/build/native/x64/WebView2Loader.dll");
        if (!dir.cdUp()) {
            break;
        }
    }
    candidates << appDir + QStringLiteral("/WebView2Loader.dll");
    for (const QString &path : candidates) {
        const QString full = QDir::cleanPath(path);
        if (!QFileInfo::exists(full)) {
            continue;
        }
        if (HMODULE mod = LoadLibraryW(reinterpret_cast<LPCWSTR>(full.utf16()))) {
            qInfo().noquote() << "[webview2] loader" << full;
            return mod;
        }
    }
    qWarning().noquote() << "[webview2] 找不到 WebView2Loader.dll，试过"
                         << candidates;
    return nullptr;
}

typedef HRESULT(STDMETHODCALLTYPE *CreateEnvFn)(
    LPCWSTR browserExecutableFolder, LPCWSTR userDataFolder,
    ICoreWebView2EnvironmentOptions *options,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *handler);

// 数据里出现 "</script>" 会把内联脚本提前关掉；JSON 里把 < 转义掉不影响语义。
QString jsEscape(const QString &json) {
    QString out = json;
    out.replace(QLatin1Char('<'), QStringLiteral("\\u003c"));
    return out;
}

template <typename Base>
class ComHandler : public Base {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(Base)) {
            *object = this;
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = static_cast<ULONG>(InterlockedDecrement(&refs_));
        if (refs == 0) {
            delete this;
        }
        return refs;
    }

protected:
    volatile LONG refs_ = 1;
};

using EnvCompleted =
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler;
using ControllerCompleted =
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler;
using WebMessage = ICoreWebView2WebMessageReceivedEventHandler;

class EnvHandler : public ComHandler<EnvCompleted> {
public:
    explicit EnvHandler(WorkWebView *owner) : owner_(owner) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result,
                                     ICoreWebView2Environment *environment) override;

private:
    WorkWebView *owner_;
};

class ControllerHandler : public ComHandler<ControllerCompleted> {
public:
    explicit ControllerHandler(WorkWebView *owner) : owner_(owner) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result,
                                     ICoreWebView2Controller *controller) override;

private:
    WorkWebView *owner_;
};

class MessageHandler : public ComHandler<WebMessage> {
public:
    explicit MessageHandler(WorkWebView *owner) : owner_(owner) {}
    HRESULT STDMETHODCALLTYPE Invoke(
        ICoreWebView2 *,
        ICoreWebView2WebMessageReceivedEventArgs *args) override;

private:
    WorkWebView *owner_;
};

// 文档就绪才能开始 ExecuteScript 喂数据；在那之前推的状态先攒着。
class NavHandler : public ComHandler<ICoreWebView2NavigationCompletedEventHandler> {
public:
    explicit NavHandler(WorkWebView *owner) : owner_(owner) {}
    HRESULT STDMETHODCALLTYPE Invoke(
        ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *args) override {
        BOOL ok = FALSE;
        if (args != nullptr) {
            args->get_IsSuccess(&ok);
        }
        owner_->handleNavigationCompleted(ok != FALSE);
        return S_OK;
    }

private:
    WorkWebView *owner_;
};

// 环境回调里要用到 ControllerHandler，所以实现挪到类外、声明之后。
HRESULT EnvHandler::Invoke(HRESULT result,
                           ICoreWebView2Environment *environment) {
    if (FAILED(result) || environment == nullptr) {
        qWarning("webview2: 环境创建失败 hr=0x%08lx",
                 static_cast<unsigned long>(result));
        return result;
    }
    HWND hwnd = reinterpret_cast<HWND>(owner_->winId());
    const HRESULT hr = environment->CreateCoreWebView2Controller(
        hwnd, new ControllerHandler(owner_));
    // 这个 environment 是调用方传进来的引用，回调返回后由 SDK 自己放；
    // 这里再 Release 一次会让后面异步的控制器创建拿到悬空指针（实测 0xC0000005）。
    if (FAILED(hr)) {
        qWarning("webview2: 请求建控制器失败 hr=0x%08lx",
                 static_cast<unsigned long>(hr));
    }
    return hr;
}

HRESULT ControllerHandler::Invoke(HRESULT result,
                                  ICoreWebView2Controller *controller) {
    if (FAILED(result) || controller == nullptr) {
        qWarning("webview2: 控制器创建失败 hr=0x%08lx",
                 static_cast<unsigned long>(result));
        return result;
    }
    ICoreWebView2 *webview = nullptr;
    if (FAILED(controller->get_CoreWebView2(&webview)) || webview == nullptr) {
        qWarning("webview2: 拿不到 CoreWebView2");
        return E_FAIL;
    }
    owner_->applyWebviewRaw(controller, webview);
    return S_OK;
}

// 页面必须 postMessage 一个「对象」：get_WebMessageAsJson 给的是那条消息的 JSON
// 形式。若页面传 JSON.stringify(obj)，这里拿到的就是一串带引号的字符串字面量，
// .object() 解出来为空，点击静默失效（实测踩过）。
HRESULT MessageHandler::Invoke(
    ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *args) {
    LPWSTR json = nullptr;
    if (FAILED(args->get_WebMessageAsJson(&json)) || json == nullptr) {
        return S_OK;
    }
    const QJsonObject obj = QJsonDocument::fromJson(
                                QString::fromWCharArray(json).toUtf8())
                                .object();
    CoTaskMemFree(json);
    if (!obj.isEmpty()) {
        owner_->handleAction(obj);
    }
    return S_OK;
}

}  // namespace

// 运行时在这两处之一：机器级或用户级安装的 Edge WebView2 Runtime。
bool WorkWebView::runtimeAvailable() {
    if (loadLoader() == nullptr) {
        return false;
    }
    const QStringList roots = {
        QStringLiteral("C:/Program Files (x86)/Microsoft/EdgeWebView/"
                       "Application"),
        QStringLiteral("C:/Program Files/Microsoft/EdgeWebView/Application"),
    };
    for (const QString &root : roots) {
        const QDir app(root);
        if (!app.exists()) {
            continue;
        }
        const QStringList versions =
            app.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        if (!versions.isEmpty()) {
            return true;
        }
    }
    return false;
}

struct WorkWebView::Private {
    HMODULE loader = nullptr;
    ICoreWebView2Controller *controller = nullptr;
    ICoreWebView2 *webview = nullptr;
    ICoreWebView2_2 *webview2 = nullptr;  // 消息回调在这版接口上
    EventRegistrationToken messageToken{};
    EventRegistrationToken navToken{};
};

WorkWebView::WorkWebView(QWidget *parent)
    : QWidget(parent), d_(new Private) {
    // WebView2 的回调要求 STA；Qt 主线程本来就是 STA，这里只是保险。
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    setAttribute(Qt::WA_NativeWindow, true);
    setAttribute(Qt::WA_DontCreateNativeAncestors, true);
    setMinimumHeight(240);
    // 不等 showEvent：页签里的子控件首次显示的时序不稳（实测 showEvent 没来），
    // 而 winId() 自己就能把 HWND 建出来，事件循环一空就动手。
    QTimer::singleShot(0, this, [this] {
        if (!webviewReady() && !creating_) {
            create();
        }
    });
}

WorkWebView::~WorkWebView() {
    if (d_->webview != nullptr && d_->navToken.value != 0) {
        d_->webview->remove_NavigationCompleted(d_->navToken);
    }
    if (d_->webview2 != nullptr) {
        d_->webview2->remove_WebMessageReceived(d_->messageToken);
        d_->webview2->Release();
    }
    if (d_->controller != nullptr) {
        d_->controller->Close();
        d_->controller->Release();
    }
    if (d_->webview != nullptr) {
        d_->webview->Release();
    }
    delete d_;
}

void WorkWebView::setSources(StateProvider provider, ActionHandler action) {
    provider_ = std::move(provider);
    action_ = std::move(action);
}

void WorkWebView::setResourceRoot(const QString &folder) {
    resourceRoot_ = folder;
}

bool WorkWebView::webviewReady() const {
    return d_->webview != nullptr;
}

void WorkWebView::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    if (!webviewReady() && !creating_) {
        create();
    }
}

void WorkWebView::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    syncBounds();
}

void WorkWebView::syncBounds() {
    if (d_->controller == nullptr) {
        return;
    }
    // WebView2 的边界是物理像素，Qt 给的是逻辑像素；控件还没布局时是 0x0，
    // 喂 0x0 之后若没人生成 resize 事件，页面就永远画不出来（实测白板）。
    //
    // 但尺寸不能取控件自己的 width()×devicePixelRatioF()：换缩放 / 改分辨率 /
    // 插拔屏之后这两个值都可能是旧的（2026-11-17 实测：窗口 1060 逻辑宽，控件还是
    // 1404、倍率还是旧的 2.65 → 喂进去 2808 物理宽，页面按 1404 CSS 排版，
    // 顶栏右侧那排「检查更新/主题/新手引导 + 窗口按钮」整块被窗口裁掉，只剩
    // 「监听」胶囊贴着右边＝用户报的「顶栏显示不全」）。顶层窗客户区是 Windows
    // 那边的当前事实，PMv2 进程下 GetClientRect 给的就是物理像素，正好是这里
    // 要的单位，两个陈旧源一次绕开。
    LONG w = 0;
    LONG h = 0;
    QWidget *top = window();
    if (top != nullptr) {
        RECT client{};
        if (GetClientRect(reinterpret_cast<HWND>(top->winId()), &client)) {
            w = client.right - client.left;
            h = client.bottom - client.top;
        }
    }
    if (w <= 0 || h <= 0) {
        // 兜底：顶层还没有 HWND 之类，退回控件尺寸 × 当前倍率。
        const qreal ratio =
            top != nullptr ? top->devicePixelRatioF() : devicePixelRatioF();
        w = static_cast<LONG>(width() * ratio);
        h = static_cast<LONG>(height() * ratio);
    } else if (top != nullptr && top != this) {
        // 控件本身也可能停在旧尺寸（它就是控制器的父窗，比边界小的话页面照样被裁）：
        // 顺手拉回顶层客户区。本工程里外壳 WebView 就是整窗（外层布局零边距、别的块
        // 都 hide），所以原点恒为 0,0。
        const QSize want = top->rect().size();
        if (want.isValid() && want.width() > 0 && want.height() > 0 &&
            size() != want) {
            setGeometry(QRect(QPoint(0, 0), want));
        }
    }
    const RECT r{0, 0, w, h};
    d_->controller->put_IsVisible(w > 0 && h > 0 ? TRUE : FALSE);
    d_->controller->put_Bounds(r);
}

void WorkWebView::create() {
    creating_ = true;
    d_->loader = loadLoader();
    if (d_->loader == nullptr) {
        qWarning("webview2: 找不到 WebView2Loader.dll");
        creating_ = false;
        return;
    }
    auto createEnv = reinterpret_cast<CreateEnvFn>(GetProcAddress(
        d_->loader, "CreateCoreWebView2EnvironmentWithOptions"));
    if (createEnv == nullptr) {
        qWarning("webview2: loader 里没有 CreateCoreWebView2EnvironmentWithOptions");
        creating_ = false;
        return;
    }
    const QString userData = QDir::tempPath() + QStringLiteral("/AgentRMCWebView2");
    QDir().mkpath(userData);
    auto *handler = new EnvHandler(this);
    const HRESULT hr = createEnv(nullptr,
                                 reinterpret_cast<LPCWSTR>(userData.utf16()),
                                 nullptr, handler);
    // 自己那份引用无论如何都交回去：调用方成功时会另加一次引用，回调跑完再放。
    handler->Release();
    if (FAILED(hr)) {
        qWarning("webview2: 启动环境失败 hr=0x%08lx",
                 static_cast<unsigned long>(hr));
        creating_ = false;
    }
}

void WorkWebView::applyWebviewRaw(void *controller, void *webview) {
    auto *ctrl = static_cast<ICoreWebView2Controller *>(controller);
    auto *view = static_cast<ICoreWebView2 *>(webview);
    // 回调参数不是归我们的引用：Invoke 返回后 SDK 就把它放了。不留 AddRef，
    // 下一次（定时器里）再 put_Bounds 就是拿悬空指针——实测 0xC0000005。
    ctrl->AddRef();
    d_->controller = ctrl;
    d_->webview = view;
    creating_ = false;

    ICoreWebView2Settings *settings = nullptr;
    if (SUCCEEDED(view->get_Settings(&settings)) && settings != nullptr) {
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_AreDevToolsEnabled(FALSE);
        settings->Release();
    }
    // 实测：Controller2 的透明背景透出的是「桌面」，不是 Qt 画好的主窗背景——
    // Chromium 的合成层和 Qt 的 backing store 不是一回事，透过来的是壁纸和别的窗口。
    // 所以这一页保持不透明，主题背景由页面自己画：素材目录映射成虚拟域名，
    // 插画 + 压暗纱走 CSS；classic 用主题纯色底。DefaultBackgroundColor 只当
    // 首帧之前的兜底色，用同一个 bg，免得闪一下白。
    const QString stateJson = provider_ ? provider_() : QStringLiteral("{}");
    const QJsonObject state =
        QJsonDocument::fromJson(stateJson.toUtf8()).object();
    const QJsonObject theme = state.value(QStringLiteral("theme")).toObject();
    COREWEBVIEW2_COLOR base{255, 11, 14, 20};
    const QColor parsed = QColor(theme.value(QStringLiteral("base")).toString());
    if (parsed.isValid()) {
        base = {static_cast<BYTE>(255), static_cast<BYTE>(parsed.red()),
                static_cast<BYTE>(parsed.green()),
                static_cast<BYTE>(parsed.blue())};
    }
    ICoreWebView2Controller2 *ctrl2 = nullptr;
    if (SUCCEEDED(ctrl->QueryInterface(__uuidof(ICoreWebView2Controller2),
                                       reinterpret_cast<void **>(&ctrl2))) &&
        ctrl2 != nullptr) {
        ctrl2->put_DefaultBackgroundColor(base);
        ctrl2->Release();
    }
    if (!resourceRoot_.isEmpty()) {
        // 虚拟域名映射挂在 ICoreWebView2_3 上；映射本身留在 webview 里，不用留接口指针。
        ICoreWebView2_3 *view3 = nullptr;
        if (SUCCEEDED(view->QueryInterface(__uuidof(ICoreWebView2_3),
                                           reinterpret_cast<void **>(&view3))) &&
            view3 != nullptr) {
            const HRESULT mapped = view3->SetVirtualHostNameToFolderMapping(
                reinterpret_cast<LPCWSTR>(
                    QStringLiteral("agentrmc.theme").utf16()),
                reinterpret_cast<LPCWSTR>(resourceRoot_.utf16()),
                COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
            if (FAILED(mapped)) {
                qWarning("webview2: 主题素材域名映射失败 hr=0x%08lx",
                         static_cast<unsigned long>(mapped));
            }
            view3->Release();
        } else {
            qWarning("webview2: 拿不到 ICoreWebView2_3，主题背景图不可用");
        }
    }

    ICoreWebView2_2 *view2 = nullptr;
    if (FAILED(view->QueryInterface(__uuidof(ICoreWebView2_2),
                                    reinterpret_cast<void **>(&view2))) ||
        view2 == nullptr) {
        qWarning("webview2: 拿不到 ICoreWebView2_2，点击回传不可用");
        pendingRefresh_ = false;
        pushState(stateJson);
        return;
    }
    d_->webview2 = view2;

    auto *nav = new NavHandler(this);
    const HRESULT navAdded = view->add_NavigationCompleted(nav, &d_->navToken);
    nav->Release();
    if (FAILED(navAdded)) {
        qWarning("webview2: 挂不上导航回调 hr=0x%08lx",
                 static_cast<unsigned long>(navAdded));
    }

    auto *handler = new MessageHandler(this);
    const HRESULT added =
        view2->add_WebMessageReceived(handler, &d_->messageToken);
    handler->Release();
    if (FAILED(added)) {
        qWarning("webview2: 挂不上消息回调 hr=0x%08lx",
                 static_cast<unsigned long>(added));
    }
    pendingRefresh_ = false;
    // 创建往往发生在布局之前：先同步一次，剩下交给下一轮事件循环再补。
    syncBounds();
    QTimer::singleShot(0, this, [this] { syncBounds(); });
    pushState(stateJson);
}

void WorkWebView::handleAction(const QJsonObject &action) {
    if (action_) {
        action_(action);
    }
}

void WorkWebView::refresh() {
    if (!webviewReady()) {
        pendingRefresh_ = true;
        return;
    }
    pushState(provider_ ? provider_() : QStringLiteral("{}"));
}

void WorkWebView::pushLive(const QJsonObject &live) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(live).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setLive(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushTheme(const QJsonObject &theme) {
    if (!documentReady_ || d_->webview == nullptr) {
        refresh();
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(theme).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setTheme(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushChat(const QJsonObject &page) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(page).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setChatPage(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushSessions(const QJsonObject &catalog) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(catalog).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setSessions(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushSessionChat(const QJsonObject &page) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(page).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setSessionChat(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushSessionResult(const QJsonObject &result) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(result).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setDispatchResult(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushFiles(const QJsonObject &payload) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(payload).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setFiles(") + jsEscape(json)
                           + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushVoiceDraft(const QString &target, const QString &text) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QJsonObject payload{
        {QStringLiteral("target"), target},
        {QStringLiteral("text"), text}};
    const QString json = QString::fromUtf8(
        QJsonDocument(payload).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__voiceDraft(") + jsEscape(json)
                           + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushFilePanel(const QString &rawJson) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    // 载荷是 native 自己序列化的 JSON，直接当脚本参数递给页面，不再过
    // 一遍 QJsonObject（手机同款字段序与紧凑度）。
    const QString script = QStringLiteral("window.__setFilePanel(")
                           + jsEscape(rawJson) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushDeleteResult(const QJsonObject &result) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(result).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setDeleteResult(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushTrash(const QJsonObject &payload) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(payload).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setTrash(")
                           + jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

void WorkWebView::pushAppResult(const QJsonObject &result) {
    if (!documentReady_ || d_->webview == nullptr) {
        return;
    }
    const QString json = QString::fromUtf8(
        QJsonDocument(result).toJson(QJsonDocument::Compact));
    const QString script = QStringLiteral("window.__setAppResult(") +
                           jsEscape(json) + QStringLiteral(");");
    d_->webview->ExecuteScript(reinterpret_cast<LPCWSTR>(script.utf16()),
                               nullptr);
}

// 首帧只能整页给（NavigateToString 没有「换个 body」的写法）；文档一旦好了，
// 后面一律 ExecuteScript 只喂数据。整页重载会把选中态、滚动位置、hover 全冲掉
// （实测：标为已处理之后列表回到顶部、按钮变灰），事件一密还会闪。
void WorkWebView::pushState(const QString &stateJson) {
    if (d_->webview == nullptr) {
        return;
    }
    if (documentReady_) {
        executeState(stateJson);
        return;
    }
    if (navigating_) {
        pendingState_ = stateJson;  // 整页在路上，只留最后一次
        return;
    }
    navigating_ = true;
    pendingState_.clear();
    const QString html = htmlFor(stateJson);
    const HRESULT hr = d_->webview->NavigateToString(
        reinterpret_cast<LPCWSTR>(html.utf16()));
    if (FAILED(hr)) {
        navigating_ = false;
        qWarning("webview2: NavigateToString 失败 hr=0x%08lx",
                 static_cast<unsigned long>(hr));
    }
}

void WorkWebView::executeState(const QString &stateJson) {
    if (d_->webview == nullptr) {
        return;
    }
    const QString script = QStringLiteral("window.__setState(")
                           + jsEscape(stateJson) + QStringLiteral(");");
    const HRESULT hr = d_->webview->ExecuteScript(
        reinterpret_cast<LPCWSTR>(script.utf16()), nullptr);
    if (FAILED(hr)) {
        qWarning("webview2: ExecuteScript 失败 hr=0x%08lx",
                 static_cast<unsigned long>(hr));
    }
}

void WorkWebView::handleNavigationCompleted(bool success) {
    navigating_ = false;
    if (!success) {
        qWarning("webview2: 文档加载失败");
        return;
    }
    documentReady_ = true;
    if (!pendingState_.isEmpty()) {
        const QString pending = pendingState_;
        pendingState_.clear();
        executeState(pending);
    }
}

QString WorkWebView::htmlFor(const QString &stateJson) const {
    // 二维码库（qrcode-generator，MIT）：系统页「手机访问」卡片画配对码用。
    // 从 qrc 读进来拼在页面脚本最前面；读不到就只影响二维码，别的照常。
    QString qrLib;
    QFile qrFile(QStringLiteral(":/qrcode.js"));
    if (qrFile.open(QIODevice::ReadOnly)) {
        qrLib = QString::fromUtf8(qrFile.readAll());
    }
    // 状态由 Qt 侧一次推全（work / workers / health / theme / events）。页面只管三件事：
    // 排版、把动作发回 Qt、把 theme 里的 token 落成 CSS 变量。
    //
    // 底是页面自己画的，不是「透明透出主窗」：实测 WebView2 的透明背景透出来的是
    // 桌面，拿不到 Qt 画好的主窗背景。所以美术主题走「插画 + 压暗纱」两层背景 +
    // 一张半透明卡片（和 QFrame#card 同一套 token），classic 走主题纯色底。
    // 只有阶段色（等你处理/待验收/进行中）跟 Qt 侧一样保持硬编码，两边同色。
    return QString::fromUtf8(R"HTML(<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
<style>
 :root{
  color-scheme:light;
  --bg:#f3f5f8;
  /* classic 浅色两停同色（平涂）；美术主题由 state.theme 覆写为各自的 card.bg/card.bg2。 */
  --surface:#ffffff;--surface2:#ffffff;
  --text:#171e2a;--text-soft:#1c2331;--text-dim:#2a323f;--muted:#48525f;--muted2:#5a6472;
  --ghost:#4a5361;--faint:#8f98a3;--line:#c9d0d9;--raised:#ffffff;--accent:#4f8cff;
  --accent-hover:#6299ff;--on-accent:#ffffff;--danger:#e5484d;--warn:#d29922;
  --ok:#3fb950;--pending:#f0883e;--info:#58a6ff;
  --w6:rgba(15,23,42,.047);--w8:rgba(15,23,42,.063);--w10:rgba(15,23,42,.078);
  --w14:rgba(15,23,42,.110);--w16:rgba(15,23,42,.125);--w18:rgba(15,23,42,.141);
  --w30:rgba(15,23,42,.235);--a26:rgba(79,140,255,.102);--a36:rgba(79,140,255,.141);
  --a64:rgba(79,140,255,.251);
  --f10:10px;--f11:11px;--f12:12px;--f13:13px}
 html,body{margin:0;height:100%;background:transparent;color:var(--text);
   font-family:"Microsoft YaHei UI","Segoe UI",sans-serif;overflow:hidden}
 /* .page/.foot 自带 display:flex，会盖掉 UA 的 [hidden]{display:none}，
    藏起来的页会把头行漏在别的页下面（实测）。统一用 !important 压住。 */
 [hidden]{display:none !important}
 body{display:flex;flex-direction:column}
 .tabs{flex:0 0 auto;display:flex;gap:4px;padding:8px 12px 0}
 .tab{flex:0 0 auto;white-space:nowrap;border:1px solid transparent;
   background:transparent;color:var(--muted);
   font-size:var(--f12);padding:7px 14px;border-radius:8px;cursor:default}
 .tab:hover{color:var(--text-dim);background:var(--w8)}
 .tab.active{background:var(--a26);border-color:var(--a64);color:var(--text)}
 .tab .count{font-size:var(--f10);color:var(--muted2);margin-left:5px}
 /* 内容整体装在一张卡里：Qt 侧 buildWorkPage 就是 QFrame#card，美术主题下
    这张卡是半透明 rgba，插画从底下透过来但字有底可读。不做卡的话 11px 灰字
    直接压在立绘上，右边一列时间基本读不出来（鲸鱼娘实测）。
    CSS 注释只能用星号斜杠：写成 // 会让紧跟其后的整条规则被解析器丢掉。 */
 .card{flex:1 1 auto;min-height:0;display:flex;flex-direction:column;
   margin:10px 14px 14px;padding:13px 14px 0;border-radius:16px;
   border:1px solid var(--w18);
   background:linear-gradient(180deg,var(--surface),var(--surface2))}
 .page{flex:1 1 auto;min-height:0;display:flex;flex-direction:column}
 .head{flex:0 0 auto;display:flex;align-items:center;gap:8px;flex-wrap:wrap}
 .total{font-size:var(--f13);font-weight:700;color:var(--text)}
 /* 阶段筛选：分段按钮组，数量常驻（含 0）位置不跳动，点击即筛选。 */
 .fseg{display:inline-flex;align-items:center;gap:2px;padding:2px;
   border-radius:10px;background:var(--w6);border:1px solid var(--w14);
   box-sizing:border-box;max-width:100%;overflow-x:auto;scrollbar-width:none}
 .fbtn{border:1px solid transparent;background:transparent;color:var(--muted);
   font-family:inherit;font-size:var(--f11);height:calc(var(--f11) + 12px);
   padding:0 7px;border-radius:8px;display:inline-flex;align-items:center;
   gap:4px;cursor:pointer;white-space:nowrap;box-sizing:border-box;flex:0 0 auto}
 .fbtn:hover{color:var(--text);background:var(--w8)}
 .fbtn.on{background:var(--a26);color:var(--accent);font-weight:600;
   border-color:var(--a64)}
 .fbtn .fdot{width:6px;height:6px;border-radius:50%;flex:0 0 auto}
 .fbtn .n{font-size:var(--f10);color:var(--faint);font-variant-numeric:tabular-nums}
 .fbtn.on .n{color:var(--accent)}
 .spacer{margin-left:auto}
 /* 下拉/输入框跟 Qt 侧一套：半透明底 + 细描边。原来用 --raised（不透明
    #161d2a）+ --line（浅板岩灰），在美术主题的半透明卡片上是一块块实心
    黑砖，2026-11-10 用户反馈「下拉颜色太重」。 */
 /* select 与 .btn 统一高度/圆角/垂直居中（跟随字号倍率），同行不再一高一矮。 */
 select{font-size:var(--f11);color:var(--text);background:var(--w8);
   border:1px solid var(--w14);border-radius:9px;padding:0 8px;
   height:calc(var(--f11) + 18px);box-sizing:border-box}
 select:hover{background:var(--w10);border-color:var(--w30)}
 select:focus{outline:none;background:var(--w10);border-color:var(--accent)}
 /* 原生 select 展开层（WebView2/Chromium）：底用 applyTheme 算出的实色 --panel，
    字用主题主字色；配合 html 的 color-scheme 深/浅，禁止深色主题下白底浅字。
    option:checked/hover 给主题色高亮，所有页面（按键映射/模型/文件等）统一。 */
 select option, select optgroup{background-color:var(--panel,var(--raised));
   color:var(--text)}
 select option:checked, select option:hover{
   background-color:var(--option-hi,var(--a36,var(--a26)));color:var(--text)}
 select option:disabled{color:var(--faint)}
 .ghost{border:0;background:transparent;color:var(--text-dim);
   font-size:var(--f11);padding:2px 6px;cursor:default}
 .ghost:hover{color:var(--accent)}
 /* 待办头部 #filter select 与右侧 .ghost 文字按钮同一行：高度对齐。 */
 .head .ghost{height:calc(var(--f11) + 18px);padding:0 8px;
   display:inline-flex;align-items:center;justify-content:center;
   box-sizing:border-box}
 /* 待我处理头部一行放完：总数放健康行右端，头部只留阶段分段 + 排序 + Worker + 多选，
    最小窗口宽度（900px）下四个阶段按钮完整可见、不横向滚动。 */
 #work .head{flex-wrap:nowrap;gap:6px}
 #work .head .msel,#work .head .ghost{flex:0 0 auto}
 #work .head .msel[data-for="wsort"]{width:90px}
 #work .head .msel[data-for="filter"]{width:116px}
 #chips{flex:0 0 auto;overflow:visible}
 .health{flex:0 0 auto;display:flex;align-items:center;gap:8px;color:var(--muted);
   font-size:var(--f11);margin-top:6px}
 .health #total{white-space:nowrap;color:var(--muted2)}
 .list{flex:1 1 auto;min-height:0;overflow-y:auto;margin-top:6px;
   scrollbar-width:none}
 .list::-webkit-scrollbar{width:0;height:0}
 .row{position:relative;padding:8px 96px 8px 21px;cursor:default}
 .row:hover{background:var(--w6)}
 .row.sel{background:var(--a36)}
 .row.msel{background:var(--w10);border-radius:8px}
 .rowacts{position:absolute;right:10px;top:50%;transform:translateY(-50%);
   display:flex;gap:4px}
 /* 行内两键：回到 Agent = 箭头进窗口（切到宿主窗口），标为已处理 = 对勾。
     去描边、16px 图标、和顶栏同一档 7px 圆角，两处图标语言统一
     （2026-11-17 用户：看看回到 Agent 和标记已处理怎么优化下图标）。
     常态不做降透明处理：0.55~0.72 实测在 1x 屏上几乎看不见，得悬停才找得到。 */
 .icobtn{width:30px;height:30px;border-radius:7px;border:0;background:transparent;
   color:var(--muted);display:flex;align-items:center;justify-content:center;
   padding:0;cursor:pointer}
 .icobtn svg{width:16px;height:16px;display:block;pointer-events:none}
 .icobtn:hover{background:var(--w10);color:var(--accent)}
 .icobtn.ack:hover{background:var(--ok);color:#fff}
 .bar{position:absolute;left:9px;top:12px;width:3px;height:32px;border-radius:2px}
 .l1{display:flex;align-items:baseline;gap:8px;white-space:nowrap;overflow:hidden}
 .name{font-weight:600;font-size:var(--f12);color:var(--text)}
 .stage{font-size:var(--f10)}
 .where{font-size:var(--f10);color:var(--muted2);overflow:hidden;
   text-overflow:ellipsis}
 .time{margin-left:auto;font-size:var(--f10);color:var(--ghost)}
 .l2{font-size:var(--f11);margin-top:2px;color:var(--text-soft);
   white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
 /* 事件行照 QListWidget#logList::item：5px 6px 内边距、圆角、hover 一层 w6；
    长文案折行（Qt 侧 wordWrap=true），时间戳和正文之间是两个空格。 */
 .ev{padding:5px 6px;border-radius:6px;font-size:var(--f11);line-height:1.5;
   white-space:pre-wrap;word-break:break-word}
 .ev:hover{background:var(--w6)}
 /* 系统页：几行读数 + 手机访问/Agent 指针卡 + Worker 表 + 底部按钮。
     中间整块装进 .sysscroll 自己滚（用户 2026-11-21：卡片展开后内容超高，
     页面没有滚动容器，窗口把下方内容裁掉、滚轮也够不到）；底部按钮留在
     滚动区外，始终贴在卡片底边。表头/行用 grid 对齐。 */
 .lines{flex:0 0 auto;font-size:var(--f11);color:var(--muted);line-height:1.75;
   word-break:break-word}
 .sysscroll{flex:1 1 auto;min-height:0;display:flex;flex-direction:column;
   overflow-y:auto;scrollbar-width:none;padding-right:4px}
 .sysscroll::-webkit-scrollbar{width:0;height:0}
 .wtable{flex:0 0 auto;margin-top:6px;font-size:var(--f11)}
 .wrow{display:grid;grid-template-columns:1.3fr .8fr .5fr .7fr .6fr .55fr;
   gap:6px;padding:5px 6px;border-bottom:1px solid var(--w8);align-items:center}
 .wrow.head{color:var(--muted2);font-size:var(--f10);border-bottom:1px solid var(--w14)}
 .wrow:nth-child(even){background:var(--w6)}
 .wrow .wfg{color:var(--accent)}
 /* 手机访问卡片：开关行常驻，开启后展开网址/配对二维码/设备列表。 */
 .lanbox{flex:0 0 auto;margin-top:8px;padding:8px 10px;border-radius:10px;
   border:1px solid var(--w14);background:var(--w6)}
 .lanhead{display:flex;align-items:center;gap:8px}
 .lanrow{display:flex;align-items:center;gap:8px;margin-top:6px;flex-wrap:wrap}
 #lanQrWrap{display:flex;align-items:center;gap:12px;margin-top:8px}
 #lanQr svg{display:block;width:200px;height:200px;border-radius:8px}
 #lanDevices{margin-top:6px}
 .landev{display:flex;align-items:center;gap:8px;padding:3px 0;font-size:var(--f11)}
 .landev .dn{color:var(--text);flex:0 0 auto;max-width:45%;overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap}
 .landev .dm{color:var(--muted2);font-size:var(--f10);margin-right:auto;
   min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 /* 按键映射：场景行 + 键位/手势表 + 底部提示和接管开关。 */
 .keyhead{flex:0 0 auto;display:flex;align-items:flex-start;gap:8px}
 .scene{display:flex;align-items:baseline;gap:6px;min-width:0;flex:1}
 .dot{width:6px;height:6px;border-radius:3px;flex:0 0 auto;align-self:center}
 .scname{font-weight:600;font-size:var(--f12);color:var(--text);white-space:nowrap}
 .scrule{font-size:var(--f10);color:var(--muted2);overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap}
 .maphead{display:flex;gap:8px;padding:6px 11px 6px 7px;font-size:var(--f10);
   color:var(--muted2);border-bottom:1px solid var(--w10)}
 .maphead .k{width:88px;flex:0 0 88px}
 .maphead .g{flex:1}
 .mapgtitle{display:flex;align-items:center;gap:8px;padding:6px 2px 2px;
   font-size:var(--f10);color:var(--muted2)}
 .hair2{flex:1;height:1px;background:var(--w14)}
 .keyrow{display:flex;align-items:center;gap:8px;padding:2px 4px;
   border-radius:6px}
 .keyrow.sel{background:var(--a26)}
 .keycell{width:88px;flex:0 0 88px;display:flex;align-items:center;gap:7px;
   padding-left:3px;cursor:default;overflow:hidden}
 .keycell .glyph{width:16px;text-align:center;color:var(--muted);flex:0 0 auto}
 .keycell .kname{font-size:var(--f11);color:var(--text-dim);white-space:nowrap;
   overflow:hidden;text-overflow:ellipsis}
 .gcell{flex:1;min-width:0;padding:3px 8px;border-radius:6px;cursor:default}
 .gcell.edit:hover{background:var(--w6)}
 .gcell .t{font-size:var(--f11);color:var(--text-soft);white-space:nowrap;
   overflow:hidden;text-overflow:ellipsis}
 .gcell .e{font-size:var(--f10);color:var(--muted2);white-space:nowrap;
   overflow:hidden;text-overflow:ellipsis}
 .gcell.off .t{color:var(--muted)}
 /* 开关：和 Qt ToggleSwitch 同形状的胶囊。 */
 .sw{width:36px;height:19px;border-radius:10px;border:1px solid var(--w18);
   background:var(--w10);position:relative;padding:0;cursor:default;flex:0 0 auto}
 .sw::after{content:"";position:absolute;left:2px;top:2px;width:13px;height:13px;
   border-radius:50%;background:var(--muted);transition:left .12s ease}
 .sw.on{background:var(--a36);border-color:var(--a64)}
 .sw.on::after{left:19px;background:var(--accent)}
 .swlabel{font-size:var(--f10);color:var(--muted2);white-space:nowrap}
 /* 应用页 */
 .sectitle{font-size:var(--f12);font-weight:700;color:var(--text)}
 .mutedline{font-size:var(--f11);color:var(--muted);line-height:1.6}
/* 应用页：图标瀑布流。列数在 renderApps 里按容器宽度和条目数挑最均衡的
   紧凑排布，卡片高度随内容变化，短列自动补位（CSS columns 天然瀑布流）。 */
#apList{column-gap:8px}
.appcard{position:relative;break-inside:avoid;display:flex;flex-direction:column;
  align-items:center;gap:4px;padding:7px 6px;border-radius:12px;
  border:0;background:transparent;cursor:default;margin:0 0 8px}
.appcard::before{content:'';position:absolute;inset:0;border-radius:inherit;
  background:var(--w6);opacity:0;pointer-events:none;transition:opacity .12s ease}
.appcard:hover::before{opacity:1}
.appcard.on{cursor:pointer}
.appcard .aico{width:40px;height:40px;display:flex;align-items:center;
  justify-content:center}
.appcard .aico img{width:40px;height:40px;display:block;border-radius:9px}
.appcard .aname{font-size:var(--f11);color:var(--text);font-weight:600;
  text-align:center;line-height:1.25;word-break:break-word;display:-webkit-box;
  -webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden;max-width:100%}
.appcard .astate{font-size:9px;color:var(--muted2);text-align:center;
  line-height:1.4;border:1px solid var(--w14);background:var(--w6);
  border-radius:6px;padding:1px 6px;max-width:100%;overflow:hidden;
  text-overflow:ellipsis;white-space:nowrap}
.appcard .astate.accent{color:var(--accent);border-color:var(--a64);
  background:var(--a26)}
.appcard .astate.miss{color:var(--warn);border-color:var(--w30)}
)HTML") + QString::fromUtf8(R"HTML(.appcard.editing{cursor:default}
.appcard .adel{position:absolute;top:2px;right:2px;width:24px;height:24px;
  border-radius:7px;border:0;background:var(--w10);color:var(--muted);
)HTML") + QString::fromUtf8(R"HTML(  font-size:13px;font-weight:700;line-height:1;display:flex;align-items:center;
  justify-content:center;cursor:pointer;padding:0;
  transition:background .12s ease,color .12s ease}
.appcard .adel::after{content:'';position:absolute;inset:-5px;border-radius:8px}
.appcard .adel:hover,.appcard .adel:focus-visible{background:var(--danger);
  color:var(--on-accent)}
/* 头部动作改用纯图标按钮：添加应用（+）为主按钮，编辑/重新扫描/恢复默认
   是轻量图标键；hover 淡底反馈，tooltip / aria-label 给完整说明。 */
.apacts{display:flex;align-items:center;gap:2px}
.iconbtn{width:30px;height:30px;padding:0;display:inline-flex;
  align-items:center;justify-content:center;border:1px solid transparent;
  border-radius:8px;background:transparent;color:var(--muted);cursor:default;
  font-family:inherit}
.iconbtn svg{width:17px;height:17px;display:block;pointer-events:none}
.iconbtn.apedit svg{width:19px;height:19px}
.iconbtn:hover{background:var(--w8);color:var(--text)}
.iconbtn:active{background:var(--w14)}
)HTML") + QString::fromUtf8(R"HTML(.iconbtn[hidden]{display:none !important}
.iconbtn.on{border-color:var(--a64);background:var(--a26);color:var(--accent)}
.iconbtn.apadd{width:32px;height:32px;background:var(--accent);
  color:var(--on-accent);border-color:transparent;border-radius:9px}
.iconbtn.apadd:hover{background:var(--accent-hover);color:var(--on-accent)}
.iconbtn.apadd:active{background:var(--accent)}
#apSummary{flex:1 1 auto;min-width:0;white-space:nowrap;overflow:hidden;
  text-overflow:ellipsis}
 /* 应用页编辑：添加/移除弹层（深色卡片风格、颜色走主题 token、无可见滚动条）、
    来源目录列表、操作提示条。弹层整体收紧纵向留白；来源列表固定高度内部滚，
    底部用渐隐提示还有内容，不出现可见滚动条。 */
.apnotice{flex:0 0 auto;margin-top:6px;padding:6px 9px;border-radius:8px;
  font-size:var(--f10);color:var(--text-dim);background:var(--w6);
  border:1px solid var(--w14)}
.apnotice.bad{color:var(--warn);border-color:var(--w30)}
.apmask{position:fixed;inset:0;z-index:60;background:rgba(0,0,0,.42);
  display:flex;align-items:center;justify-content:center;padding:16px}
.apdlg{width:min(560px,100%);max-height:min(600px,calc(100vh - 32px));
  display:flex;flex-direction:column;gap:9px;padding:14px 16px 12px;
  border-radius:14px;border:1px solid var(--w18);box-sizing:border-box;
  background:var(--panel,#fff);box-shadow:0 14px 40px var(--w30);
  overflow:hidden}
.apdhead{flex:0 0 auto;display:flex;align-items:center;gap:8px;min-height:20px}
.apdhead .ghost{font-size:16px;line-height:1;padding:0 4px}
.apdbody{flex:1 1 auto;min-height:0;display:flex;flex-direction:column;gap:7px;
  overflow-y:auto;scrollbar-width:none;padding-right:1px}
.apdbody::-webkit-scrollbar{width:0;height:0}
.apsrcbar{flex:0 0 auto;display:flex;align-items:center;gap:8px;min-width:0}
.aptabs{display:inline-flex;align-items:center;gap:3px;padding:2px;
  border:1px solid var(--w14);border-radius:9px;background:var(--w6);
  flex:0 0 auto}
.aptab{border:0;background:transparent;color:var(--muted);font-size:var(--f10);
  border-radius:7px;padding:4px 8px;cursor:default;display:inline-flex;
  align-items:center;gap:4px;white-space:nowrap;font-family:inherit}
.aptab:hover{color:var(--text);background:var(--w8)}
.aptab.on{background:var(--a26);color:var(--accent);font-weight:600}
.aptab .apcount{font-size:9px;color:var(--faint);
  font-variant-numeric:tabular-nums;font-weight:400}
.aptab.on .apcount{color:var(--accent)}
.apsearch{position:relative;flex:1 1 auto;min-width:0}
.apfilter{width:100%;height:30px;font-size:var(--f11);color:var(--text);
  background:var(--w6);border:1px solid var(--w14);border-radius:9px;
  padding:0 26px 0 9px;outline:none;font-family:inherit;box-sizing:border-box}
.apfilter:focus{border-color:var(--a64);background:var(--w8)}
.apfilter::placeholder{color:var(--muted2)}
.apclear{position:absolute;right:4px;top:50%;transform:translateY(-50%);
  width:22px;height:22px;border:0;border-radius:6px;background:transparent;
  color:var(--muted2);font-size:14px;line-height:1;display:flex;
  align-items:center;justify-content:center;cursor:default;padding:0}
.apclear:hover{background:var(--w10);color:var(--text)}
.apclear[hidden]{display:none !important}
.apsrcwrap{position:relative;flex:0 0 auto}
.apsrc{height:176px;overflow-y:auto;scrollbar-width:none;
  border:1px solid var(--w14);border-radius:9px;background:var(--w6);
  padding:3px;box-sizing:border-box}
.apsrc::-webkit-scrollbar{width:0;height:0}
.apfade{position:absolute;left:1px;right:1px;bottom:1px;height:22px;
  border-radius:0 0 8px 8px;pointer-events:none;opacity:0;
  background:linear-gradient(to bottom, transparent, var(--panel,#fff));
  transition:opacity .12s ease}
.apsrcwrap.can-scroll:not(.at-end) .apfade{opacity:1}
.apsrcitem{width:100%;display:grid;grid-template-columns:minmax(0,1fr) auto;
  grid-template-areas:"nm tag" "pt sel";align-items:center;column-gap:8px;
  border:0;border-radius:7px;background:transparent;color:var(--text-dim);
  padding:5px 8px;text-align:left;cursor:default;min-height:40px;
  box-sizing:border-box;font-family:inherit}
.apsrcitem + .apsrcitem{margin-top:2px}
.apsrcitem:hover{background:var(--w10)}
.apsrcitem.on{background:var(--a26);box-shadow:inset 0 0 0 1px var(--a64)}
.apsrcitem .nm{grid-area:nm;font-size:var(--f11);font-weight:600;
  color:var(--text);overflow:hidden;text-overflow:ellipsis;
  white-space:nowrap}
.apsrcitem .tag{grid-area:tag;font-size:9px;color:var(--muted2);
  background:var(--w6);border:1px solid var(--w14);border-radius:5px;
  padding:1px 5px;max-width:96px;overflow:hidden;text-overflow:ellipsis;
  white-space:nowrap;line-height:1.4}
.apsrcitem .pt{grid-area:pt;font-size:10px;color:var(--muted2);
  overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.apsrcitem .sel{grid-area:sel;font-size:9.5px;font-weight:600;
  color:var(--accent);white-space:nowrap;display:none}
.apsrcitem.on .sel{display:block}
.apsrcitem.on .tag{border-color:var(--a64);color:var(--accent);
  background:transparent}
.apsrcempty{padding:16px 8px;font-size:var(--f11);color:var(--muted2);
  text-align:center}
.appicked{flex:0 0 auto;min-height:16px;font-size:10px;line-height:16px;
  color:var(--muted2);overflow:hidden;text-overflow:ellipsis;
  white-space:nowrap}
.appicked.on{color:var(--accent)}
.apgrid{display:grid;grid-template-columns:minmax(0,1.15fr) minmax(0,1fr);
  gap:8px;flex:0 0 auto}
.apfield{display:flex;flex-direction:column;gap:3px;font-size:10px;
  color:var(--muted2);min-width:0}
.aplabel{display:flex;align-items:center;gap:4px;font-size:10px;
  color:var(--muted2);white-space:nowrap}
.aplabel i{font-style:normal;color:var(--warn)}
.aplabel em{font-style:normal;color:var(--faint);font-size:9px}
.apfield input{width:100%;height:31px;font-size:var(--f11);color:var(--text);
  background:var(--w6);border:1px solid var(--w14);border-radius:8px;
  padding:0 9px;outline:none;font-family:inherit;box-sizing:border-box}
.apfield input:hover{border-color:var(--w30)}
.apfield input:focus{border-color:var(--a64);background:var(--w8)}
.apfield input::placeholder{color:var(--faint)}
.aprow{display:flex;gap:6px;align-items:stretch}
.aprow input{flex:1;min-width:0}
.aprow .btn{height:31px;padding:0 12px;border-radius:8px;box-sizing:border-box;
  display:inline-flex;align-items:center;justify-content:center;
  white-space:nowrap;flex:0 0 auto}
.aperr{font-size:10px;line-height:14px;color:var(--warn)}
.aperr[hidden]{display:none !important}
.apnote{flex:0 0 auto;font-size:10px;line-height:14px;color:var(--muted2);
  word-break:break-word}
.apnote.bad{color:var(--warn)}
.apnote[hidden]{display:none !important}
.apdfoot{flex:0 0 auto;display:flex;align-items:center;gap:8px;padding-top:2px}
.apdfoot .spacer{flex:1 1 auto}
.apdfoot .btn{height:30px;padding:0 14px;display:inline-flex;align-items:center;
  justify-content:center;box-sizing:border-box}
.apdfoot .btn.primary:disabled{background:var(--w8);color:var(--faint);
  border-color:transparent}
.apctext{font-size:var(--f11);color:var(--text-dim);line-height:1.6;
  word-break:break-word}
 /* 使用引导：整页内部滚（同 Qt QScrollArea），行是 92px 键 + 说明。 */
 .guide{flex:1 1 auto;min-height:0;overflow-y:auto;padding-right:4px;
   scrollbar-width:none}
 .guide::-webkit-scrollbar{width:0;height:0}
 .gsec{margin-bottom:14px}
 .ghead{font-weight:600;font-size:var(--f11);color:var(--text);margin-bottom:6px}
 .grow{display:flex;gap:8px;font-size:var(--f11);line-height:1.65;margin-bottom:5px}
 .gk{width:92px;flex:0 0 92px;color:var(--muted2)}
 .gt{flex:1;color:var(--text-dim);word-break:break-word}
 .links{display:flex;align-items:center;gap:8px;margin-top:12px;flex-wrap:wrap}
 .empty{flex:1 1 auto;padding:48px 16px;text-align:center}
 .empty h3{font-size:var(--f12);margin:0 0 6px;font-weight:600;color:var(--text)}
 .empty p{font-size:var(--f11);color:var(--muted);margin:0 0 12px;line-height:1.6;
   white-space:pre-line}
 .foot{flex:0 0 auto;display:flex;align-items:center;gap:8px;padding:8px 0 12px}
 .hair{height:1px;background:var(--w10)}
 .hint{font-size:var(--f11);color:var(--ghost);margin-right:auto}
 .btn{border:1px solid var(--w18);background:transparent;color:var(--text-dim);
   font-size:var(--f11);border-radius:9px;padding:6px 12px;cursor:default;
   height:calc(var(--f11) + 18px);box-sizing:border-box}
 .btn:hover{color:var(--text);background:var(--w8)}
 .btn.primary{background:var(--accent);border-color:transparent;color:var(--on-accent);
   font-weight:600;padding:6px 14px}
 .btn.primary:hover{background:var(--accent-hover)}
 .btn:disabled{color:var(--faint);background:transparent;border-color:var(--w10)}
 .btn.primary:disabled{background:var(--w8);border-color:transparent}
 /* 窄窗时按钮自己收边距，别把左栏头部那排挤成折行（实测 250px 左栏 +
    头部按钮在窄窗下会竖排）。 */
 @media (max-width:1040px){
   .btn{padding:6px 9px}
   .lhead .hbtn{padding:2px 4px}
 }
 .placeholder{flex:1 1 auto;padding:40px;text-align:center;color:var(--muted);
   font-size:var(--f12)}
/* 派发页：Agent 胶囊 + 项目分组 + 会话行；组可折叠，归档/未分类任务单列。 */
.dsphead{flex:0 0 auto;display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.dsp-summary{font-size:var(--f11);color:var(--muted)}
.dspchips{flex:0 0 auto;display:flex;align-items:center;gap:6px;flex-wrap:wrap;
  margin-top:7px}
.dspagent{display:flex;align-items:center;gap:6px;min-height:28px;padding:0 10px;
  border:1px solid var(--w14);border-radius:8px;background:var(--w6);
  color:var(--text-dim);font-size:var(--f11);cursor:default}
.dspagent:hover{background:var(--w10)}
.dspagent.on{border-color:var(--a64);background:var(--a26);color:var(--accent);
  font-weight:600}
.dspagent .st{width:6px;height:6px;border-radius:50%;background:var(--faint);
  flex:0 0 6px}
.dspagent .st.on{background:var(--ok)}
.dspagent .n{font-size:var(--f10);color:var(--faint)}
.dspagent.on .n{color:var(--accent)}
#dspList{margin-top:4px}
.dspgroup{margin:0}
.dspghead{display:flex;align-items:center;gap:6px;width:100%;min-height:32px;
  margin:0;padding:5px 5px;border:0;border-radius:6px;background:transparent;
  color:var(--muted2);font-size:var(--f11);font-weight:600;text-align:left;
  cursor:default}
.dspghead:hover{background:var(--w6)}
.dspgchev{font-size:13px;line-height:1;color:var(--faint);
  transform:rotate(90deg);transition:transform .16s ease;flex:0 0 auto}
.dspgroup.closed .dspgchev{transform:rotate(0deg)}
.dspgname{flex:0 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;
  white-space:nowrap}
.dspgarch{flex:0 0 auto;font-size:9.5px;font-weight:600;color:var(--warn);
  border:1px solid var(--w14);border-radius:6px;padding:0 5px;line-height:1.5}
.dspgcount{margin-left:auto;flex:0 0 auto;font-size:var(--f10);
  color:var(--faint);background:var(--w6);border-radius:7px;padding:1px 6px}
/* 已归档是整个列表的底部分区：一条分隔线把它跟活跃项目隔开，整区默认收起。
   归档会话仍按项目分组，但组头不再每行重复「已归档」徽标——区头已经说过了。
   清理入口就长在区头右侧：清理的对象是这一区，不该跑到顶栏去够。 */
.dspsec{margin-top:12px;border-top:1px solid var(--w14);padding-top:3px}
.dspsechead{display:flex;align-items:center;gap:6px;min-height:30px}
.dspsecfold{display:flex;align-items:center;gap:6px;flex:1;min-width:0;
  margin:0;padding:4px 5px;border:0;border-radius:6px;background:transparent;
  color:var(--muted);font-size:var(--f10);font-weight:600;letter-spacing:.02em;
  text-align:left;cursor:default}
.dspsecfold:hover{background:var(--w6)}
.dspsecchev{flex:0 0 auto;font-size:12px;line-height:1;color:var(--faint);
  transform:rotate(90deg);transition:transform .16s ease}
.dspsec.closed .dspsecchev{transform:rotate(0deg)}
.dspsecname{flex:0 0 auto}
.dspseccount{flex:0 0 auto;margin-left:auto;font-size:var(--f10);color:var(--faint);
  background:var(--w6);border-radius:7px;padding:1px 6px}
.dspsecclean{flex:0 0 auto;height:22px;padding:0 8px;border:1px solid var(--w14);
  border-radius:6px;background:transparent;color:var(--muted2);
  font-size:var(--f10);cursor:default}
.dspsecclean:hover{background:var(--w10);color:var(--text)}
.dspsecclean.on{border-color:var(--a64);background:var(--a26);color:var(--accent);
  font-weight:600}
.dspsecclean:disabled{opacity:.45}
.dspsecempty{padding:9px 6px;font-size:var(--f10);color:var(--muted2)}
.dspsecbody[hidden]{display:none}
.dspsecbody .dspghead{color:var(--muted);font-weight:500}
.dspbody[hidden]{display:none}
.dspsess{display:flex;align-items:center;gap:10px;padding:7px 9px;
  border-radius:8px;border-bottom:1px solid var(--w8);cursor:default}
.dspsess:hover{background:var(--w6)}
.dspsess.readonly{opacity:.82}
.dspsess .t{flex:1;min-width:0}
.dspsess .title{font-size:var(--f12);font-weight:600;color:var(--text);
  overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dspsess .sub{display:flex;align-items:center;gap:8px;margin-top:2px;
  font-size:var(--f10);color:var(--muted2);min-width:0}
.dspsess .sub .u{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dspsess .rt{flex:0 0 auto;color:var(--faint)}
.dspsess .ro{flex:0 0 auto;color:var(--warn)}
.dspsess .st{flex:0 0 auto;font-size:var(--f10);padding:1px 6px;border-radius:7px;
  background:var(--w6)}
.dspsess .arr{flex:0 0 auto;font-size:16px;color:var(--faint)}
.dspempty{padding:34px 18px;text-align:center;color:var(--muted);
  font-size:var(--f11);line-height:1.7}
.dspempty b{display:block;color:var(--text);font-size:var(--f12);margin-bottom:5px}
.dspnotice{flex:0 0 auto;margin-top:6px;padding:6px 9px;border-radius:8px;
)HTML") + QString::fromUtf8(R"HTML(  font-size:var(--f10);line-height:1.55;color:var(--text-dim);
  background:var(--w6);border:1px solid var(--w14);word-break:break-all}
.dspnotice.bad{color:var(--warn);border-color:var(--w30)}
.dspsess.clean{cursor:default}
)HTML") + QString::fromUtf8(R"HTML(.dspsess.clean:hover{background:var(--a26)}
.dspsess.clean.sel{background:var(--a26);border-color:var(--a64)}
.dspcheck{width:16px;height:16px;border-radius:5px;border:1.5px solid var(--w30);
  background:var(--w6);flex:0 0 16px;display:flex;align-items:center;
  justify-content:center;color:var(--on-accent);font-size:10px;font-weight:700}
.dspcheck.on{background:var(--accent);border-color:var(--accent)}
.dspcheck.on::before{content:'✓'}
/* 会话行删除键：文字「删除」改成垃圾桶图标（用户 2026-11-21）。
   和待办行 .icobtn / 顶栏 .tico 同一套线性图标 + 7px 圆角；描边常态
   透明（保留 1px 让 hover 时尺寸不跳），hover 才出 danger 色，
)HTML") + QString::fromUtf8(R"HTML(   语义靠 title + aria-label 兜住。 */
.dspdel{flex:0 0 auto;width:26px;height:26px;border:1px solid transparent;
  border-radius:7px;background:transparent;color:var(--faint);
  display:inline-flex;align-items:center;justify-content:center;
  padding:0;cursor:default;font-family:inherit}
)HTML") + QString::fromUtf8(R"HTML(.dspdel svg{width:15px;height:15px;display:block;pointer-events:none}
.dspdel:hover{color:var(--danger);border-color:var(--w14);background:var(--w6)}
.dspdel:disabled{opacity:.45}
.dspbatch{flex:0 0 auto;display:flex;align-items:center;gap:8px;padding:8px 2px 12px;
  border-top:1px solid var(--w14);margin-top:4px}
.dspbatch #dspBatchCount{font-size:var(--f11);font-weight:600;color:var(--accent)}
#dspTrash.on{border-color:var(--accent);color:var(--accent)}
#dspBatchToggle.on{border-color:var(--danger);color:var(--danger)}
.dsptrashhead{display:flex;align-items:center;gap:8px;padding:10px}
.dsptrashtitle{font-size:var(--f12);font-weight:600;color:var(--text)}
.dsptrashhead .spacer{flex:1}
.dsptrashnote{padding:0 10px 10px;font-size:var(--f11);color:var(--text-dim);line-height:1.5}
.dsptrashrow{display:flex;align-items:center;gap:10px;padding:9px 10px;border-top:1px solid var(--line)}
.dsptrashmain{flex:1;min-width:0}
.dsptrashttl{font-size:var(--f12);color:var(--text);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.dsptrashmeta{font-size:var(--f11);color:var(--text-dim);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;margin-top:2px}
.dsptrashops{display:flex;gap:6px;flex:0 0 auto;align-items:center}
#dspTrash.on{color:var(--accent);border-color:var(--accent)}
.dspbatch .btn.primary{background:var(--danger);border-color:var(--danger)}
/* 聊天页：点待办进入，打开即最新记录；旧记录上翻按页加载。
   滚动条隐藏（全局约定），上下渐隐暗示可滚；新消息 pill 不打断读历史。 */
 .chathead{flex:0 0 auto;display:flex;align-items:center;gap:8px}
 /* 返回键只留箭头图标（「待办 / 派发」只作 title + aria-label），做成方形块，
    和手机页同一条规矩：位置够也别再塞文字。 */
 #chatBack,#dchatBack{width:28px;height:28px;padding:0;display:inline-flex;
   align-items:center;justify-content:center;flex:0 0 auto}
 #chatBack svg,#dchatBack svg{width:15px;height:15px;display:block;pointer-events:none}
 .chathead .name{font-weight:700;font-size:var(--f13);overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap;min-width:0;flex:0 1 auto}
 /* stage 徽章与 meta（Agent·项目）不许被长标题挤掉：固定不收缩。 */
 .chathead .stage{flex:0 0 auto}
 .chathead .time{flex:0 0 auto;max-width:40%;overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap}
 .chatwrap{flex:1 1 auto;min-height:0;position:relative;margin-top:8px}
 .chatlist{position:absolute;inset:0;overflow-y:auto;scrollbar-width:none;
   display:flex;flex-direction:column;gap:8px;padding:12px 6px}
 .chatlist::-webkit-scrollbar{width:0;height:0}
 .chatfade{position:absolute;left:0;right:0;height:16px;pointer-events:none;z-index:1}
 .chatfade.top{top:0;background:linear-gradient(180deg,var(--surface),transparent)}
 .chatfade.bottom{bottom:0;background:linear-gradient(0deg,var(--surface2),transparent)}
 /* Agent 回复平铺全文（长代码/长文不用气泡挤宽度），「我」的话保留右侧气泡。 */
 .bub{flex:0 0 auto;font-size:var(--f12);line-height:1.6;white-space:pre-wrap;
   word-break:break-word}
 .bub.user{align-self:flex-end;max-width:82%;padding:8px 12px;border-radius:12px;
   background:var(--a26);border:1px solid var(--a64);color:var(--text)}
 .bub.assistant{align-self:stretch;max-width:100%;padding:2px 4px;
   color:var(--text-soft)}
 .bub .who{display:block;font-weight:600;font-size:var(--f10);color:var(--muted);
   margin-bottom:2px}
 .bub .bt{display:block;font-size:var(--f10);color:var(--muted2);margin-top:4px}
 /* 系统信息行：工具调用耗时 / 后台任务完成。灰色一行，别抢对话气泡的重量。 */
 .bubsys{flex:0 0 auto;align-self:stretch;display:flex;align-items:baseline;gap:8px;
   margin:2px 0;padding:2px 4px 2px 9px;border-left:2px solid var(--w14);
   font-size:var(--f11);line-height:1.5;color:var(--muted)}
 .bubsys .t{flex:1;min-width:0;word-break:break-word}
 .bubsys .bt{flex:0 0 auto;margin:0;font-size:var(--f10);color:var(--faint)}
 /* 底部实时行：还在跑但要跟历史系统信息区分开——一颗呼吸的点 + 主色竖线。 */
 .bublive{border-left-color:var(--accent);color:var(--text-soft)}
 .bublive .dot{flex:0 0 auto;width:6px;height:6px;border-radius:50%;
   background:var(--accent);align-self:center;animation:bublive 1.6s ease-in-out infinite}
 @keyframes bublive{0%,100%{opacity:.35}50%{opacity:1}}
 .reqcard{flex:0 0 auto;align-self:stretch;margin:6px 0;padding:10px 12px;
   border-radius:10px;background:var(--w8);border:1px solid var(--a64)}
 .reqbtn{display:block;width:100%;text-align:left;margin:4px 0;padding:8px 10px;
   border-radius:8px;border:1px solid var(--a36);background:transparent;
   font-size:var(--f12);color:var(--text)}
 .reqbtn:hover{background:var(--w6)}
 .reqbtn.on{border-color:var(--accent);background:var(--a26)}
 .reqcustom{display:block;width:100%;box-sizing:border-box;margin:4px 0;
   padding:8px 10px;border-radius:8px;border:1px solid var(--a36);
   background:transparent;font-size:var(--f12);color:var(--text)}
 .reqsend{margin-top:6px}
 .reqrow{display:flex;gap:8px;margin-top:6px}
 .reqrow .reqbtn{flex:1;width:auto;text-align:center}
 .reqstate{font-size:var(--f11);color:var(--muted);margin-top:4px}
 .reqhead{font-weight:600;font-size:var(--f12);color:var(--text);margin-bottom:4px}
 .reqreason{font-size:var(--f11);color:var(--text-soft);white-space:pre-wrap;
   word-break:break-word;margin-bottom:4px}
 .reqq{margin:4px 0}
 .reqqt{font-size:var(--f12);color:var(--text);white-space:pre-wrap;word-break:break-word}
 .reqopt{font-size:var(--f11);color:var(--text-soft);padding:1px 0 1px 8px}
 .reqhint{font-size:var(--f10);color:var(--muted2);margin-top:6px}
 .chatload{align-self:center;font-size:var(--f10);color:var(--muted2);padding:4px;
   flex:0 0 auto}
 .chatempty{flex:1;display:flex;align-items:center;justify-content:center;
   color:var(--muted);font-size:var(--f12);text-align:center;padding:20px;
   line-height:1.7;white-space:pre-line}
  /* 底部输入区重构（2026-11-18）：composer 卡片——状态行（notice/重启键）在上，
     输入卡在下。输入改多行 textarea（Shift+Enter 换行、Enter 发送、自增高），
     模型胶囊与发送键整合进卡内底行；颜色全走主题 token。桌面与手机页同构。 */
  /* 底部留白：composer 卡片不能贴死窗口底边（用户 2026-11-18：紧贴不好看，
     要呼吸感）。左右留白由页面容器给，这里只补下边，做成比左右略大一点。 */
  .chatfoot{flex:0 0 auto;position:relative;margin-top:8px;padding-bottom:16px}
  /* .chatfoot 在 .page（display:flex）里，UA 的 [hidden] 压不住它自己的
     display，聊天页隐藏时输入区会漏在其它页下面（同 .page 的历史坑）。 */
  .chatfoot[hidden]{display:none !important}
  .cbar{display:flex;align-items:center;gap:8px}
  .cbar[hidden]{display:none !important}
  .cbar-acts{display:flex;align-items:center;gap:6px;flex:0 0 auto}
  .cnotice{flex:1;min-width:0;font-size:var(--f11);color:var(--text-dim);
    line-height:1.55;word-break:break-word;white-space:pre-wrap;padding:5px 9px;
    border-radius:8px;background:var(--w6);border:1px solid var(--w14);
    animation:crise .18s ease}
  .cnotice.good{color:var(--ok);border-color:var(--a64);background:var(--a26)}
  .cnotice.bad{color:var(--warn);border-color:var(--w30)}
  .crise{border:1px solid var(--w30);background:transparent;color:var(--warn);
    font-size:var(--f10);border-radius:8px;padding:3px 9px;cursor:default;
    white-space:nowrap;flex:0 0 auto}
  .crise:hover{background:var(--w6)}
  .cbox{display:flex;flex-direction:column;gap:5px;margin-top:7px;
    padding:7px 9px 6px;border-radius:14px;border:1px solid var(--w14);
    background:var(--w6);transition:border-color .14s ease,background .14s ease}
  .cbox:focus-within{border-color:var(--a64);background:var(--w8)}
  .cbox textarea{width:100%;box-sizing:border-box;min-height:30px;max-height:132px;
    overflow-y:auto;scrollbar-width:none;resize:none;border:none;outline:none;
    background:transparent;font-size:var(--f12);line-height:1.55;color:var(--text);
    font-family:inherit;padding:4px 2px 0;display:block}
  .cbox textarea::-webkit-scrollbar{width:0;height:0}
  .cbox textarea::placeholder{color:var(--muted2)}
  .cbox textarea:disabled{color:var(--faint);cursor:default}
  /* 附件条（桌面端）：本机路径直接引用、不复制文件，所以不带图片预览——
     file:// 在 WebView2 里读不到，缩略图留空用文件图标。超出横向滚动。 */
  .catts{display:flex;gap:6px;overflow-x:auto;scrollbar-width:none;
    padding:1px 0 2px}
  .catts[hidden]{display:none !important}
  .catts::-webkit-scrollbar{width:0;height:0}
  .catt{flex:0 0 auto;display:flex;align-items:center;gap:5px;max-width:250px;
    padding:3px 4px 3px 3px;border-radius:8px;background:var(--w10);
    border:1px solid var(--w14)}
  .catt .ic{width:22px;height:22px;display:flex;align-items:center;
    justify-content:center;border-radius:6px;background:var(--w8);
    color:var(--text-dim);flex:0 0 auto}
  .catt .ic svg{width:12px;height:12px;display:block}
  .catt b{font-weight:400;font-size:var(--f10);overflow:hidden;
    text-overflow:ellipsis;white-space:nowrap;min-width:0}
  .catt .sz{font-style:normal;font-size:var(--f10);color:var(--muted2);
    flex:0 0 auto}
  .catt .x{flex:0 0 auto;width:18px;height:18px;border:none;background:transparent;
    color:var(--muted2);font-size:13px;line-height:1;cursor:default;padding:0;
    font-family:inherit;border-radius:50%}
  .catt .x:hover{background:var(--w14);color:var(--text)}
  /* 📎 图标键：和模型胶囊同排，视觉上是 composer 的工具位。 */
  .cico{flex:0 0 auto;width:26px;height:26px;display:flex;align-items:center;
    justify-content:center;border:none;border-radius:7px;background:transparent;
    color:var(--text-dim);cursor:default;padding:0}
  .cico:hover{background:var(--w10);color:var(--text)}
  .cico svg{width:15px;height:15px;display:block;pointer-events:none}
 .cico.cmic.rec,.cico.cmic.rec:hover{color:var(--danger);background:var(--w10);box-shadow:inset 0 0 0 1px var(--danger)}
 .cico.cmic:disabled{opacity:.45}
  .cico:disabled{color:var(--faint)}
  .crow{display:flex;align-items:center;gap:6px;flex-wrap:nowrap}
  .chint{font-size:var(--f10);color:var(--ghost);margin-right:auto;
    white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
  .cchars{font-size:var(--f10);color:var(--muted2);flex:0 0 auto;
    font-variant-numeric:tabular-nums}
  .cchars.warn{color:var(--pending)}
  .cchars.over{color:var(--danger)}
  /* 纯图标圆形按钮（用户 2026-11-18：别写「派发」、要圆的）。宽=高 27，
     半径 50%，进行中换旋转环，切换时尺寸不跳。文字只留在 title/aria-label。 */
  /* 用户气泡里的附件条：正文里的「请查看文件：路径」已摘掉，只留文件名。 */
  .bubatts{display:flex;flex-wrap:wrap;gap:6px;margin-top:6px}
  .bubatt{display:inline-flex;align-items:center;gap:5px;max-width:260px;
    padding:4px 9px;border-radius:8px;background:var(--w10);
    border:1px solid var(--w14);font-size:var(--f11);color:var(--text-soft)}
  .bubatt .ic{display:flex;color:var(--muted)}
  .bubatt .ic svg{width:13px;height:13px;display:block}
  .bubatt b{font-weight:500;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
  .csend{flex:0 0 auto;display:inline-flex;align-items:center;justify-content:center;
    border:none;border-radius:50%;width:27px;height:27px;padding:0;cursor:default;
    color:var(--on-accent);background:var(--accent);
    transition:background .12s ease,opacity .12s ease}
  .csend:hover{background:var(--accent-hover)}
  .csend svg{width:13px;height:13px;display:block;pointer-events:none}
  .csend svg.cspin{animation:cspin .8s linear infinite}
  @keyframes cspin{to{transform:rotate(360deg)}}
  .csend:disabled{background:var(--w10);color:var(--faint);cursor:default}
  /* 运行中：同一颗键变成「停止生成」（实心方块，危险色描边不抢眼） */
  .csend.stopmode{background:var(--w10);color:var(--danger);
    box-shadow:inset 0 0 0 1px var(--danger)}
  .csend.stopmode:hover{background:var(--w18)}
  .csend.stopmode svg{width:11px;height:11px}
  @keyframes crise{from{opacity:0;transform:translateY(3px)}to{opacity:1;
    transform:none}}
  @media (prefers-reduced-motion:reduce){
    .cnotice,.csend,.cbox{animation:none;transition:none}}
  /* 模型选择（对齐 ZCode remote v4）：胶囊「选择模型 ⌄」/「模型名 档位 ⌄」；
    一级＝‹ 上一步 + 供应商行（立方体图标+名+API 徽标+✓/›）+ 底部「管理模型」，
    二级＝「模型」分组 + 模型行 + 思考强度滑杆。与手机页同款。 */
  .modelchip{flex:0 0 auto;max-width:46%;display:flex;align-items:center;gap:4px;
    font-size:var(--f11);color:var(--text-dim);background:transparent;
    border:none;border-radius:8px;padding:4px 7px;
    font-family:inherit;cursor:default;overflow:hidden}
  .modelchip:hover{background:var(--w10);color:var(--text)}
 .modelchip b{font-weight:400;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap}
 .modelchip .lvl{flex:0 0 auto;color:var(--muted)}
 /* 展形箭头：「⌄」这个字符在 YaHei 里基线沉底，跟文字排一行看起来掉到
    胶囊下沿（用户 2026-11-19）。改内联 SVG，靠 flex 居中，与发送/附件图标同风格。 */
 .modelchip .caret{flex:0 0 auto;color:var(--muted);display:inline-flex;
   align-items:center}
 .modelchip .caret svg{width:11px;height:11px;display:block}
  .mpanel{position:absolute;left:0;right:0;bottom:calc(100% + 8px);z-index:30;
)HTML") + QString::fromUtf8(R"HTML(    /* 面板必须实心：主题的 card.bg 在美术主题下是半透明，直接当背景用会透出
       底下聊天气泡，字糊成一片（用户 2026-11-18 反馈）。
)HTML") + QString::fromUtf8(R"HTML(       背景由 applyTheme 算出实色后**直接写内联样式**（见 setPanelSolid），
       这里的声明只是首帧兜底。
)HTML") + QString::fromUtf8(R"HTML(       两个坑都别再踩：① backdrop-filter 配 border-radius 会整块渲染成洋红；
       ② overflow:hidden 的圆角遮罩同样会出洋红——列表本来也不会溢出，
       干脆不用它裁。 */
    background:#fff;
    border:1px solid var(--w14);border-radius:12px;
    box-shadow:0 10px 28px rgba(15,23,42,.22)}
 .mpback{display:block;width:100%;text-align:left;background:var(--w8);
   border:none;border-bottom:1px solid var(--w10);color:var(--text);
   font-size:var(--f12);padding:9px 12px;font-family:inherit;cursor:default}
 .mpback[hidden]{display:none}
 .mplist{max-height:280px;overflow-y:auto;scrollbar-width:none}
 .mplist::-webkit-scrollbar{display:none;width:0}
 .mprow{width:100%;display:flex;align-items:center;gap:8px;padding:9px 12px;
   background:none;border:none;border-bottom:1px solid var(--w6);
   font-size:var(--f12);color:var(--text);text-align:left;
   font-family:inherit;cursor:default}
 .mprow:last-child{border-bottom:none}
 .mprow:hover{background:var(--w6)}
)HTML") + QString::fromUtf8(R"HTML( .mprow .mpico{flex:0 0 auto;color:var(--muted);display:flex;align-items:center}
 .mprow .mpname{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap}
 .badge{font-size:var(--f11);color:var(--muted);background:var(--w8);
   border-radius:5px;padding:1px 6px}
 .mprow .check{flex:0 0 auto;color:var(--muted)}
 .mprow .fwd{flex:0 0 auto;color:var(--muted)}
 .mpsec{padding:8px 12px 2px;font-size:var(--f11);color:var(--muted)}
 /* 顶栏图标按钮（刷新 / 产物与文件）：文字按钮改成图标，布局与手机端
   同构——meta 在左、右侧两个 28px 圆角图标，hover 提亮。 */
 .tico{flex:0 0 auto;display:inline-flex;align-items:center;justify-content:center;
   width:28px;height:28px;border:none;border-radius:8px;background:transparent;
   color:var(--text-dim);cursor:default;padding:0;font-family:inherit}
 .tico:hover{background:var(--w10);color:var(--text)}
 .tico svg{width:17px;height:17px;display:block;pointer-events:none}
 /* 顶栏「产物与文件」入口 + 下拉面板（手机页面板的桌面版） */
 .fplink{flex:0 0 auto;cursor:default;color:var(--accent);font-size:var(--f11);
   white-space:nowrap}
 .fplink:hover{text-decoration:underline}
 .fppanel{position:fixed;left:auto;bottom:auto;right:auto;z-index:60;
   width:min(430px,92vw);max-height:360px;overflow-y:auto;scrollbar-width:none}
 .fppanel::-webkit-scrollbar{display:none;width:0}
 .fphead{display:flex;align-items:center;gap:8px;padding:9px 12px;
   border-bottom:1px solid var(--w14)}
 .fphead b{font-size:var(--f13)}
 .fphead .fpcnt{flex:1;min-width:0;color:var(--muted);font-size:var(--f11);
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .fphead .fpx{border:0;background:transparent;color:var(--muted);font-size:16px;
   padding:0 2px;font-family:inherit;cursor:default}
 .frow{cursor:default}
 .frow .mpname b{font-weight:600;display:block;overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap}
 .fdir{display:block;font-size:var(--f10);color:var(--muted);font-weight:400;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .fsize{flex:0 0 auto;font-size:var(--f11);color:var(--muted2)}
 .fempty{padding:10px 12px;color:var(--muted);font-size:var(--f12)}
 .mpfoot{padding:9px 12px;border-top:1px solid var(--w10);
   font-size:var(--f12);color:var(--text);cursor:default}
 .mpfoot[hidden]{display:none}
 .mpcommit{display:block;width:100%;padding:9px 12px;border:0;
   border-top:1px solid var(--w10);background:var(--w8);color:var(--text);
   font-family:inherit;font-size:var(--f12);text-align:left;cursor:default}
 .mpcommit:hover{background:var(--w12)}
 .mpcommit[hidden]{display:none}
 .mpthought{padding:9px 12px;border-top:1px solid var(--w10)}
 .mpthought[hidden]{display:none}
 .mpthought .trow{display:flex;align-items:center;gap:5px;margin-bottom:6px;
   font-size:var(--f11);color:var(--muted)}
 .mpthought .trow .tkey{flex:1}
 .mpthought .trow b{color:var(--text);font-weight:600}
 .mpchips{display:flex;flex-wrap:wrap;gap:5px}
 .mpchip{min-height:28px;padding:3px 10px;border-radius:8px;
   border:1px solid var(--w14);background:var(--w6);color:var(--text-dim);
   font-family:inherit;font-size:var(--f11)}
 .mpchip:hover{background:var(--w10)}
 .mpchip.on{border-color:var(--a64);background:var(--a26);color:var(--accent);
   font-weight:600}
 .newpill{position:absolute;left:50%;transform:translateX(-50%);bottom:10px;z-index:2;
   border:1px solid var(--a64);background:var(--accent);color:var(--on-accent);
   font-size:var(--f11);font-weight:600;border-radius:12px;padding:4px 12px;
   cursor:default}

 /* ---------- 整窗外壳：顶栏 + 左栏（Qt chrome 藏起来后由这里画） ---------- */
 #topbar{flex:0 0 44px;display:flex;align-items:center;gap:10px;
   padding:8px 10px 4px 16px}
 .brandlogo{width:22px;height:22px;border-radius:6px;background:var(--accent);
   color:var(--on-accent);font-weight:700;font-size:var(--f12);
   display:flex;align-items:center;justify-content:center;flex:0 0 22px}
 .brand{font-size:var(--f13);font-weight:700;color:var(--text)}
 /* 监听态只留一颗点（2026-11-17 用户：监听中只保留绿点）：胶囊的边框和「监听中」
    三个字都是常驻噪音，而顶栏右侧的节奏应该由图标主导。点还是开关本身——
    点一下开始/停止，悬停给 tooltip，无障碍名在 aria-label 上。
    点了以外的地方不再是 6px 小点：8px + 一圈淡绿光晕，静默时也能看出「在听」。 */
 .pill{width:28px;height:26px;display:flex;align-items:center;
   justify-content:center;border:0;border-radius:7px;background:transparent;
   padding:0;flex:0 0 28px;cursor:default}
 .pill:hover{background:var(--w10)}
 .pill .dot{width:8px;height:8px;border-radius:50%;background:var(--line);
   flex:0 0 8px;transition:background .12s,box-shadow .12s}
 .pill .dot.on{background:var(--ok);box-shadow:0 0 0 3px rgba(63,185,80,.16)}
 .dot{width:6px;height:6px;border-radius:3px;background:var(--line);flex:0 0 6px}
 .dot.on{background:var(--ok)}
 .hbtn{border:0;background:transparent;color:var(--text-dim);
   font-size:var(--f11);padding:2px 6px;cursor:default}
 .hbtn:hover{color:var(--accent)}
 .hbtn.boxed{border:1px solid var(--w18);border-radius:8px;padding:4px 10px}
 .hbtn.boxed:hover{background:var(--w8);color:var(--text)}
 .hbtn:disabled{color:var(--faint)}
 /* 顶栏右侧两排键（2026-11-17 用户：能图标化的就图标化，大小要和谐）：
    检查更新/主题/新手引导从文字键改成图标键，和窗口键共用 28×26 网格、7px 圆角、
    16px 图标（currentColor，跟主题与浅色模式）、同一档悬停底。文字按钮排一排
    宽度差太多，一列看过去节奏是断的；图标等宽以后整排才齐。
    类名用 topico 不用 icobtn —— 后者是列表行内的动作键，同名会互相覆盖。 */
 .hgroup{display:flex;align-items:center;gap:2px;margin-left:4px}
 .wgroup{display:flex;align-items:center;gap:2px;margin-left:8px}
 .topico{width:28px;height:26px;border:0;border-radius:7px;background:transparent;
   color:var(--text-dim);display:flex;align-items:center;justify-content:center;
   flex:0 0 28px;padding:0;cursor:default}
 .topico svg{width:16px;height:16px;display:block;pointer-events:none}
 .topico:hover{background:var(--w10);color:var(--text)}
 .topico:active{background:var(--w14)}
 /* 新手引导不再画外框（2026-11-17 用户：问号外面矩形框多余）：三颗动作键完全同构。 */
 .winbtn{width:28px;height:26px;border:0;border-radius:7px;background:transparent;
   color:var(--text-dim);display:flex;align-items:center;justify-content:center;
   cursor:default;flex:0 0 28px;padding:0}
 .winbtn svg{width:16px;height:16px;display:block;pointer-events:none}
 .winbtn:hover{background:var(--w10);color:var(--text)}
 .winbtn.close:hover{background:var(--danger);color:#fff}
 .winbtn .grest{display:none}
 .winbtn.maxed .gmax{display:none}
 .winbtn.maxed .grest{display:block}
 #main{flex:1 1 auto;min-height:0;display:flex;gap:12px;padding:12px 14px 14px}
 #left{flex:0 0 286px;width:286px;min-height:0;display:flex;flex-direction:column}
 #lremote{flex:1;min-height:0;display:flex;flex-direction:column;gap:12px}
 .panel{display:flex;flex-direction:column;gap:8px;min-height:0;
   padding:13px 16px;border-radius:16px;border:1px solid var(--w18);
   background:linear-gradient(180deg,var(--surface),var(--surface2))}
 #vcard{flex:1 1 auto}
 #rcard{flex:0 0 auto;max-height:392px}
 #lvoice{flex:1 1 auto}
 .lhead{display:flex;align-items:center;gap:8px;flex:0 0 auto}
 .ltitle{font-size:var(--f11);font-weight:700;color:var(--muted);
   letter-spacing:1px;white-space:nowrap;flex:0 0 auto}
 .lhead .spacer{margin-left:auto}
 .vstate{border:1px solid var(--w14);background:var(--w6);border-radius:10px;
   padding:8px;font-size:var(--f11);color:var(--text-dim);min-height:48px;
   display:flex;flex-direction:column;justify-content:center;gap:2px;
   word-break:break-word}
 .vstate.accent{color:var(--accent)}
 .vstate.warn{color:var(--warn)}
 .vstate.drop{border:1px dashed var(--a64);background:var(--a26);
   color:var(--accent)}
 .vstate .tr{color:var(--text)}
 .tools{display:flex;gap:6px;flex:0 0 auto}
 .wave{height:46px;flex:0 0 46px;border-radius:12px;border:1px solid var(--w18);
   background:var(--w8);display:flex;align-items:center;justify-content:flex-start;
   gap:8px;cursor:pointer;overflow:hidden;padding:0 12px}
 .wave.on{background:var(--a26);border-color:var(--a64)}
 .wave.rec{background:rgba(63,185,80,.14);border-color:rgba(63,185,80,.45)}
 .w-ico{flex:0 0 auto;display:inline-flex;align-items:center;color:var(--muted)}
 .wave.on .w-ico{color:var(--accent)}
 .wave.rec .w-ico{color:var(--ok)}
 .w-txt{flex:0 0 auto;font-size:var(--f11);font-weight:600;color:var(--text);white-space:nowrap}
 .w-bars{flex:1 1 auto;min-width:0;height:100%;display:flex;align-items:center;
   justify-content:space-between;gap:2px;padding:0 2px}
 .wave .w-bars i{display:block;width:3px;min-width:1px;flex:0 1 3px;border-radius:2px;
   background:var(--muted);height:6px}
 .wave.on .w-bars i{background:var(--accent)}
 .wave.rec .w-bars i{background:var(--ok)}
 .picker{display:flex;gap:6px;flex:0 0 auto}
 .picker select{flex:1;min-width:0}
 .lfoot{font-size:var(--f10);color:var(--muted);flex:0 0 auto}
 .badge{font-size:var(--f10);color:var(--muted2);background:var(--w8);
   border:1px solid var(--w14);padding:2px 8px;border-radius:8px}
 .rbody{display:flex;gap:10px;flex:1 1 auto;min-height:0}
 .rdev{flex:0 0 92px;width:92px;height:268px;background:#0b0e14;
   border-radius:14px;position:relative}
 .rk{position:absolute;width:22px;height:22px;border-radius:50%;
   background:#161d2a;border:1px solid #232c3b;color:#8f98a3;
   display:flex;align-items:center;justify-content:center;font-size:10px}
 .rk.vol{width:12px;height:34px;border-radius:6px}
 .rk.mode{border-color:var(--a64);color:var(--accent)}
 .rk.lit{border-color:var(--accent);color:var(--accent);background:var(--a26)}
 .rlegend{flex:1;min-width:0;display:flex;flex-direction:column;gap:5px;
   font-size:var(--f10);overflow:hidden}
 .rl{display:flex;gap:6px;align-items:baseline;color:var(--text-dim);
   white-space:nowrap;overflow:hidden}
 .rl .g{flex:0 0 14px;width:14px;text-align:center;color:var(--muted)}
 .rl .a{overflow:hidden;text-overflow:ellipsis}
 .rl.ir{color:var(--muted)}
 .rl.lit{color:var(--accent)}
 .rfoot{display:flex;align-items:center;gap:7px;font-size:var(--f10);
   color:var(--muted);flex:0 0 auto}
 .rfoot .spacer{margin-left:auto}
 .vhist{flex:1 1 auto;min-height:0;overflow-y:auto;scrollbar-width:none;
   display:flex;flex-direction:column;gap:2px}
 .vhist::-webkit-scrollbar{width:0;height:0}
 .vh{font-size:var(--f11);padding:4px 6px;border-radius:6px;
   word-break:break-word;cursor:pointer;flex:0 0 auto;max-width:88%}
 .vh.out{color:var(--text);text-align:right;margin-left:auto;background:var(--w8)}
 .vh.in{color:var(--accent);text-align:left;margin-right:auto;background:var(--w6)}
 .vh:hover{background:var(--w6)}
 .vcomp{margin-top:0;padding:7px 10px 6px;gap:5px}
 .vcomp input{width:100%;box-sizing:border-box;height:30px;min-height:30px;border:none;outline:none;
   background:transparent;font-family:inherit;font-size:var(--f12);color:var(--text);
   padding:4px 2px 0;display:block}
 .vcomp input::placeholder{color:var(--muted2)}
 .vcomp input:focus{background:transparent;border:none;box-shadow:none}
 .vcomp .crow{gap:5px}
 .vcomp .csend{margin-left:auto}
 .vsplit{position:relative;display:inline-flex;align-items:center;flex:0 0 auto}
 .vmic{width:30px;height:30px;flex:0 0 30px;display:inline-flex;align-items:center;justify-content:center;
   border:none;border-radius:50%;background:transparent;color:var(--muted);padding:0;cursor:default}
 .vmic:hover{background:var(--w10)}
 .vmic.rec,.vmic.rec:hover{background:var(--w10);color:var(--danger);box-shadow:inset 0 0 0 1px var(--danger)}
 .vmic svg{width:16px;height:16px;display:block;pointer-events:none}
 .varrow{width:20px;height:30px;flex:0 0 20px;display:inline-flex;align-items:center;justify-content:center;
   border:none;border-radius:7px;background:transparent;color:var(--muted);padding:0;margin-left:-3px;cursor:default}
 .varrow:hover,.varrow.on{background:var(--w10);color:var(--text)}
 .varrow svg{width:12px;height:12px;pointer-events:none}
 .lwrap{position:relative;flex:1 1 auto;min-width:0;display:flex}
 .lchip{display:inline-flex;align-items:center;gap:6px;height:30px;max-width:100%;min-width:0;
   padding:0 8px;border:1px solid transparent;border-radius:8px;background:transparent;
   color:var(--text-dim);font-family:inherit;font-size:var(--f11);font-weight:500;cursor:default}
 .lchip:hover,.lchip.on{background:var(--w10);color:var(--text)}
 .lchip .cdot{flex:0 0 5px;width:5px;height:5px;border-radius:50%;background:var(--accent)}
 .lchip.off .cdot{background:var(--faint)}
 .lchip .ltxt{flex:0 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;text-align:left}
 .lchip svg{flex:0 0 12px;width:12px;height:12px;pointer-events:none}
 .vpop{box-sizing:border-box;position:absolute;left:0;bottom:calc(100% + 6px);width:218px;
   background:var(--panel);border:1px solid var(--w18);border-radius:10px;padding:5px;
   box-shadow:0 10px 28px rgba(0,0,0,.22);z-index:60;display:flex;flex-direction:column;gap:1px}
 .vpop[hidden]{display:none !important}
 .vpop .vsec{font-size:10px;color:var(--muted);padding:4px 8px 3px}
 .vpop .vitem{display:flex;align-items:center;gap:6px;width:100%;padding:6px 8px;border:none;border-radius:7px;
   background:transparent;color:var(--text);font-family:inherit;font-size:var(--f11);text-align:left;cursor:default}
)HTML") + QString::fromUtf8(R"HTML( .vpop .vitem:hover{background:var(--w8)}
)HTML") + QString::fromUtf8(R"HTML( .vpop .vitem.sel{background:var(--a26);color:var(--accent)}
 .vpop .vitem .vname{flex:1 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .vpop .vbadge{flex:0 0 auto;font-size:10px;color:var(--muted);background:var(--w8);border-radius:5px;padding:1px 5px}
 .vpop .vcheck{flex:0 0 12px;width:12px;font-size:11px;color:var(--accent);text-align:center}
 .vpop .vsep{height:1px;background:var(--w14);margin:4px 4px}
 .vpop .vitem.vcfg{color:var(--text-dim)}
 .lpop{left:auto;right:0;width:210px;box-sizing:border-box}
 .vrow{display:flex;align-items:center;gap:6px}
 /* 输入框和下拉同一套：半透明底 + 细描边，悬停加深一档、聚焦换主题色。
    原来用 --raised（不透明 #161d2a）+ --line（浅板岩灰），在美术主题的
    半透明卡片上就是一块实心黑砖（2026-11-10 用户反馈「就重在下拉/输入框」）。 */
 .vpbtn{border:1px solid var(--w14);background:var(--w6);color:var(--text-dim);
   font-family:inherit;font-size:var(--f10);height:calc(var(--f10) + 14px);
   padding:0 9px;border-radius:8px;display:inline-flex;align-items:center;
   justify-content:center;white-space:nowrap;flex:0 0 auto;box-sizing:border-box;cursor:default}
)HTML") + QString::fromUtf8(R"HTML( .vpbtn:hover{background:var(--w10);color:var(--text);border-color:var(--w30)}
 .vpbtn:disabled{opacity:.45}
 .vfootbar{flex-wrap:nowrap;gap:4px}
 .vfootbar .msel[data-for="vBackend"]{flex:0 1 126px;width:auto;min-width:0}
 .vfootbar .msel-btn{height:28px;background:transparent;border-color:transparent;
   color:var(--text-dim);box-shadow:none;padding:0 6px 0 4px}
 .vfootbar .msel-btn:hover,.vfootbar .msel.open>.msel-btn{background:var(--w8);
   border-color:transparent;box-shadow:none;color:var(--text)}
 .vfootbar .btn{flex:0 0 auto;height:28px;padding:0 10px;background:transparent;
   border-color:transparent;color:var(--text-dim)}
 .vfootbar .btn:hover{background:var(--w8);color:var(--text);border-color:transparent}
 .vfootbar .btn.toggled{background:var(--a26);border-color:transparent;color:var(--accent)}
 .vfootbar #chatBtn,.vfootbar #chatBtnCard{margin-left:auto}
 .vrow input,.vrow .btn{height:calc(var(--f11) + 18px);box-sizing:border-box}
 .vrow input{font-size:var(--f11);color:var(--text);
   background:var(--w6);border:1px solid var(--w14);border-radius:8px;
   font-family:inherit}
)HTML") + QString::fromUtf8(R"HTML( .vrow input{flex:1;min-width:0;padding:0 10px}
 .vrow input::placeholder{color:var(--muted2)}
 .vrow input:hover{background:var(--w8);border-color:var(--w30)}
 .vrow input:focus{outline:none;background:var(--w8);
   border-color:var(--accent)}
 .btn.toggled{background:var(--a26);border-color:var(--a64);color:var(--accent)}
 #right{flex:1 1 auto;min-width:0;min-height:0;display:flex;
   flex-direction:column}
 #right .tabs{padding:0 2px}
 #right .card{margin:10px 0 0}
 /* ---------- 无边框窗口的边缘拖拽热区（2026-11-17 用户：整体界面宽高可拉伸缩小） ----------
    WebView2 铺满整窗，Chromium 的子窗把 WM_NCHITTEST 全吃成 HTCLIENT，系统认不出
    「鼠标在窗口边上」，所以拉边改由页面这层热区发起：按下就发 winResize，Qt 那边
    转成 WM_NCLBUTTONDOWN(HTxxx) 进系统缩放循环。5px 细条不挡点击（顶栏按钮在 8px
    内边距之下），四角 10px 给斜向缩放。 */
 .rz{position:fixed;z-index:90}
 .rz-t{left:0;right:0;top:0;height:5px;cursor:ns-resize}
 .rz-b{left:0;right:0;bottom:0;height:5px;cursor:ns-resize}
 .rz-l{top:0;bottom:0;left:0;width:5px;cursor:ew-resize}
)HTML") + QString::fromUtf8(R"HTML( .rz-r{top:0;bottom:0;right:0;width:5px;cursor:ew-resize}
 .rz-tl{left:0;top:0;width:10px;height:10px;cursor:nwse-resize}
 .rz-tr{right:0;top:0;width:10px;height:10px;cursor:nesw-resize}
 .rz-bl{left:0;bottom:0;width:10px;height:10px;cursor:nesw-resize}
 .rz-br{right:0;bottom:0;width:10px;height:10px;cursor:nwse-resize}
 /* 窗口拉窄/拉矮时先让布局让步：左栏收窄、品牌名收掉、遥控器那颗设备图收掉
    （图例还留着，功能没少）；页签在更窄时横向可滚，不换行不裁切。 */
 .tabs{overflow-x:auto;overflow-y:hidden;scrollbar-width:none}
 .tabs::-webkit-scrollbar{width:0;height:0}
 @media (max-width:1040px){
)HTML") + QString::fromUtf8(R"HTML(   /* 左栏收到 268px：再窄头部标题 + 按钮排容易折行，
     底部那排下拉也会被挤成「Sens」（实测 212/250px 都踩到）。 */
   #left{flex:0 1 268px;min-width:268px}
   .brand{display:none}
   .tab{padding:7px 10px}
   .lhead{gap:6px}
 }
 /* 头部那排按钮永不折行：窄窗宁可让标题让位，也不要把「语音」竖排。 */
 .lhead{flex-wrap:nowrap;white-space:nowrap;min-width:0}
 @media (max-height:640px){
   .rdev{display:none}
   #rcard{max-height:none}
   #topbar{flex:0 0 40px;padding:6px 10px 2px 14px}
 }

 /* 现代下拉菜单（替代原生 select 展开层）：原 select 视觉隐藏作数据源，
)HTML") + QString::fromUtf8(R"HTML(    按钮 + 实色圆角浮层 + 右侧勾选；--panel / --option-hi 由 applyTheme 算成实色。 */

 .msel{position:relative;display:inline-flex;align-items:center;min-width:0;flex:0 0 auto}
 select.msel-native{position:absolute!important;left:0!important;top:0!important;
   width:1px!important;height:1px!important;min-height:0!important;padding:0!important;
   margin:0!important;border:0!important;opacity:0!important;pointer-events:none!important;
   clip-path:inset(50%);overflow:hidden}
 .msel-txt{flex:1 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;text-align:left}
 .msel-chev{flex:0 0 12px;width:12px;height:12px;color:var(--muted);display:inline-flex;
   align-items:center;justify-content:center;transition:transform .16s ease,color .12s}
 .msel-chev svg{width:12px;height:12px;display:block}
 .msel.open .msel-chev{transform:rotate(180deg);color:var(--accent)}
 .msel-menu[hidden]{display:none !important}
 .msel-menu::-webkit-scrollbar{width:0;height:0;display:none}
 @keyframes mselIn{from{opacity:0;transform:translateY(-4px) scale(.98)}to{opacity:1;transform:none}}
 @keyframes mselInUp{from{opacity:0;transform:translateY(4px) scale(.98)}to{opacity:1;transform:none}}
 @media (prefers-reduced-motion:reduce){.msel-menu{animation:none}}
 .msel-item:disabled{opacity:.42;pointer-events:none}
 .msel-item .itxt{flex:1 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .msel-item.sel .ick{opacity:1}

 .msel{vertical-align:middle}
 .msel-btn{appearance:none;-webkit-appearance:none;font-family:inherit;
)HTML") + QString::fromUtf8(R"HTML(   font-size:var(--f11);color:var(--text);background:var(--w8);
   border:1px solid var(--w14);border-radius:9px;padding:0 7px 0 10px;
   height:calc(var(--f11) + 18px);min-width:0;width:100%;box-sizing:border-box;
   display:inline-flex;align-items:center;justify-content:space-between;gap:6px;
   cursor:default;outline:none;transition:background .12s,border-color .12s,box-shadow .12s}
 .msel-btn:hover{background:var(--w10);border-color:var(--w30)}
 .msel-btn:focus-visible{box-shadow:0 0 0 3px var(--a26);border-color:var(--accent)}
 .msel.open>.msel-btn{background:var(--w10);border-color:var(--a64);box-shadow:0 0 0 3px var(--a26)}
 .msel-btn:disabled{color:var(--faint);background:var(--w6);border-color:var(--w14);box-shadow:none}
 .msel[data-for="wsort"]{width:90px}
 .msel[data-for="filter"]{width:116px}
 .msel[data-for="kmScene"]{width:140px}
 .msel[data-for="vBackend"]{flex:1 1 auto;min-width:0}
 .picker .msel{flex:1 1 0;min-width:0}
 .msel-menu{position:fixed;z-index:2147483000;box-sizing:border-box;width:auto;
   min-width:148px;max-width:min(280px,calc(100vw - 16px));
   max-height:min(320px,calc(100vh - 24px));overflow-y:auto;scrollbar-width:none;
   padding:5px;border-radius:12px;border:1px solid var(--w18);
   background:var(--panel,var(--raised,#fff));
   box-shadow:0 12px 32px rgba(0,0,0,.20),0 2px 8px rgba(0,0,0,.10);
   animation:mselIn .13s ease-out;transform-origin:top left}
 .msel-menu.msel-up{animation-name:mselInUp;transform-origin:bottom left}
 .msel-item{display:flex;align-items:center;gap:8px;width:100%;box-sizing:border-box;
   min-height:32px;padding:4px 9px;border:0;border-radius:8px;background:transparent;
   color:var(--text);font-family:inherit;font-size:var(--f11);line-height:1.35;
   text-align:left;cursor:default;outline:none}
 .msel-item:hover{background:var(--w10)}
 .msel-item:focus{background:var(--w14)}
 .msel-item.sel{background:var(--option-hi,var(--a26));color:var(--text);font-weight:600}
 .msel-item .ick{flex:0 0 14px;width:14px;height:14px;display:inline-flex;align-items:center;
   justify-content:center;color:var(--accent);opacity:0}
 .msel-item .ick svg{width:14px;height:14px;display:block}
</style>
</head><body>
<div class="rz rz-t" data-dir="top"></div>
<div class="rz rz-b" data-dir="bottom"></div>
<div class="rz rz-l" data-dir="left"></div>
<div class="rz rz-r" data-dir="right"></div>
<div class="rz rz-tl" data-dir="topleft"></div>
<div class="rz rz-tr" data-dir="topright"></div>
<div class="rz rz-bl" data-dir="bottomleft"></div>
<div class="rz rz-br" data-dir="bottomright"></div>
<div id="topbar">
  <span class="brandlogo">A</span><span class="brand">AgentRMC</span>
  <span class="spacer" style="margin-left:auto"></span>
  <button class="pill" id="listenPill" title="监听开关：点击开始 / 停止监听" aria-label="监听开关"><span class="dot" id="listenDot"></span></button>
  <span class="hgroup">
)HTML") + QString::fromUtf8(R"HTML(  <button class="topico" id="hUpdate" title="检查更新：看看有没有新版本" aria-label="检查更新"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"><g transform="translate(12 12) scale(0.8) translate(-12 -12)" stroke-width="2.4"><polyline points="23 4 23 10 17 10"/><path d="M20.49 15a9 9 0 1 1-2.12-9.36L23 10"/></g></svg></button>
  <button class="topico" id="hTheme" title="主题与外观：换主题、调卡片不透明度与背景压暗" aria-label="主题"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"><path d="M20.1 14.9A8.6 8.6 0 1 0 16.3 19.5Q14.2 14.2 20.1 14.9Z"/><circle cx="8.6" cy="10.2" r="1.05" fill="currentColor" stroke="none"/><circle cx="12" cy="7.8" r="1.05" fill="currentColor" stroke="none"/><circle cx="15.4" cy="10.2" r="1.05" fill="currentColor" stroke="none"/></svg></button>
  <button class="topico" id="hGuide" title="新手引导：没有遥控器怎么用、怎么配对、怎么接入 Agent" aria-label="新手引导"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="8.6"/><path d="M9.5 9.7a2.6 2.6 0 0 1 5.2.8c0 1.8-2.6 2.2-2.6 3.9"/><circle cx="12" cy="17.3" r="0.95" fill="currentColor" stroke="none"/></svg></button>
  </span>
  <span class="wgroup">
  <button class="winbtn" id="wMin" title="最小化" aria-label="最小化"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round"><path d="M6 12h12"/></svg></button>
  <button class="winbtn" id="wMax" title="最大化 / 还原（双击顶栏）" aria-label="最大化 / 还原"><svg class="gmax" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linejoin="round"><rect x="5.6" y="5.6" width="12.8" height="12.8" rx="2"/></svg><svg class="grest" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"><rect x="8.6" y="8.6" width="9.8" height="9.8" rx="2"/><path d="M6.1 15.4V8.1a2 2 0 0 1 2-2h7.3"/></svg></button>
  <button class="winbtn close" id="wClose" title="关闭" aria-label="关闭"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round"><path d="M6.6 6.6l10.8 10.8M17.4 6.6L6.6 17.4"/></svg></button>
  </span>
</div>
<div id="main">
<div id="left">
  <div id="lremote">
    <div class="panel" id="vcard">
      <div class="lhead"><span class="dot" id="vDot1"></span><span class="ltitle" style="color:var(--text);letter-spacing:0">语音</span><span class="spacer"></span><button type="button" class="vpbtn" id="vMain" title="打开独立的语音面板窗口">独立窗口</button><button type="button" class="vpbtn" id="vToMain" title="切到语音面板（对话与历史记录）">语音面板</button></div>
      <div class="vstate" id="vState"></div>
      <button type="button" class="wave" id="vWave" title="语音键：点击说话，再点结束"></button>
      <div class="picker"><select id="pkAgent" title="语音发给哪个 Agent"></select><select id="pkMode" title="会话模式"></select></div>
      <div class="lfoot" id="vFoot"></div>
      <div class="vrow vfootbar"><select id="vBackend" title="语音识别方式：转发当前应用快捷键，或本地 / 云端模型"></select><button type="button" class="btn" id="chatBtnCard" title="对话模式开关：说话发给模型聊，回复用语音念出来；模型在「模型设置 → 对话 LLM」页里配">对话</button><button type="button" class="btn" id="vSettings" title="模型设置：识别模型 / 云端 ASR / 对话模型 / 语音播报">模型设置</button></div>
    </div>
    <div class="panel" id="rcard">
      <div class="lhead"><span class="ltitle">遥控器</span><span class="spacer"></span><span class="badge" id="rBadge">待机</span></div>
      <div class="rbody"><div class="rdev" id="rDev"></div><div class="rlegend" id="rLegend"></div></div>
      <div class="rfoot"><span class="dot" id="rDot"></span><span id="rState"></span><span class="spacer"></span><button class="btn" id="btSet" title="打开 Windows 蓝牙设置">蓝牙设置</button></div>
    </div>
  </div>
  <div class="panel" id="lvoice" hidden>
    <div class="lhead"><span class="dot" id="vDot2"></span><span class="ltitle" style="color:var(--text);letter-spacing:0">语音</span><span class="spacer"></span><button type="button" class="vpbtn" id="vSettings2" title="模型设置：识别 ASR / 对话 LLM / 语音播报">模型设置</button><button type="button" class="vpbtn" id="toRemote" title="返回语音卡片与遥控器">返回</button></div>
    <div class="picker"><select id="pkAgent2" title="语音发给哪个 Agent"></select><select id="pkMode2" title="会话模式"></select></div>
    <div class="vhist" id="vHist"></div>
    <div class="cbox vcomp"><input type="text" id="vTyped" placeholder="说一句话 · Enter 发送"><div class="crow"><div class="vsplit"><button type="button" class="vmic" id="vTalkBtn" title="语音：点击说话，再点结束" aria-label="语音"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><rect x="9" y="2.5" width="6" height="11" rx="3" fill="currentColor" stroke="none"/><path d="M5.5 11a6.5 6.5 0 0 0 13 0M12 17.5V21"/></svg></button><button type="button" class="varrow" id="vAsrMore" title="选择语音识别模型" aria-label="选择语音识别模型" aria-expanded="false"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="m6 9 6 6 6-6"/></svg></button><div class="vpop" id="vAsrPop" hidden></div></div><div class="lwrap"><button type="button" class="lchip off" id="vLlmChip" title="语言模型：选模型开启对话，或选关闭对话只转写粘贴" aria-expanded="false"><span class="cdot"></span><span class="ltxt">关闭对话</span><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="m6 9 6 6 6-6"/></svg></button><div class="vpop lpop" id="vLlmPop" hidden></div></div><button type="button" class="csend" id="vSend" title="发送" aria-label="发送"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 12l16-7-6.3 16-2.9-6.4L4 12Z"/></svg></button></div></div>
  </div>
</div>
<div id="right">
<div class="tabs" id="tabs"></div>
<div class="card">
<div id="work" class="page">
  <div class="head">
    <div class="fseg" id="chips" role="group" aria-label="按阶段筛选"></div>
    <span class="spacer"></span>
    <select id="wsort" title="待办排序方式" aria-label="待办排序方式">
      <option value="priority">优先级</option>
      <option value="updated">最近活跃</option>
      <option value="waiting">等待最久</option>
    </select>
    <select id="filter" title="只看某个 Worker 的待办" aria-label="按 Worker 筛选"></select>
    <button type="button" class="ghost" id="multi" title="勾选多条待办，一次性标为已处理">多选</button>
  </div>
  <div class="health" id="health"></div>
  <div class="list" id="list"></div>
</div>
<div id="dispatch" class="page" hidden>
  <div class="dsphead">
    <span class="total">派发会话</span>
    <span class="dsp-summary" id="dspSummary"></span>
    <span class="spacer"></span>
    <button class="ghost" id="dspBatchToggle" title="批量选择会话删除：文件型宿主进回收站可恢复；OpenSquilla 按官方接口真删（不可恢复）" hidden>批量删除</button>
    <button class="ghost" id="dspTrash" title="回收站：删除先进这里，可恢复；只有这里的「彻底删除」才真删" hidden>回收站</button>
  <button class="ghost" id="dspRefresh" title="重新读取各 Agent 的最近会话">刷新会话</button>
  </div>
  <div class="dspchips" id="dspAgents"></div>
  <div class="dspnotice" id="dspNotice" hidden></div>
  <div class="list" id="dspList"></div>
  <div class="dspempty" id="dspEmpty" hidden>
    <b>还没有可读的会话</b>
    Agent 产生过会话后，这里会按项目列出来。目录只读，不改动宿主当前会话。
  </div>
  <div class="dspbatch" id="dspBatch" hidden>
    <span id="dspBatchCount">已选 0 条</span>
    <button class="ghost" id="dspCheckAll">全选</button>
    <span class="spacer"></span>
    <button class="btn primary" id="dspDelete">删除所选</button>
    <button class="ghost" id="dspBatchCancel">取消</button>
  </div>
</div>
<div id="dchat" class="page" hidden></div>
<div id="chat" class="page" hidden></div>
<div class="mpanel fppanel" id="fpPanel" hidden></div>
<div id="empty" class="empty" hidden>
  <h3>没有需要你处理的事</h3>
  <p>Agent 等你确认、或任务做完时，这里会自动出现一条。
先给 Qoder / ZCode / WorkBuddy 装上 agentrmc-bridge 插件。</p>
  <button class="btn" id="workGuide">看怎么接入 Agent</button>
  <button class="btn" id="workReset" hidden>查看全部待办</button>
</div>
<div id="events" class="page" hidden>
  <div class="head">
    <span class="total" id="evCount">0 条</span>
    <span class="spacer"></span>
    <button class="ghost" id="evClear">清空</button>
  </div>
  <div class="list" id="evList"></div>
  <div class="empty" id="evEmpty" hidden>
    <h3>还没有事件</h3>
    <p>遥控器按键、语音转写、Agent 通知都会按时间记在这里，
排查「按了没反应」时先看这一页。</p>
  </div>
</div>
<div id="system" class="page" hidden>
  <div class="sysscroll">
  <div class="head"><span class="sectitle">系统健康</span></div>
  <div class="lines" id="sysLines" style="margin-top:8px"></div>
  <div class="lanbox" id="lanBox">
    <div class="lanhead">
      <span class="sectitle">手机访问</span>
      <span class="swlabel" id="lanState">已关闭</span>
      <span class="spacer"></span>
      <button class="sw" id="lanSw" title="开启后局域网里的手机可配对访问待办与派发；默认关闭，可随时吊销设备"></button>
    </div>
    <div id="lanBody" hidden>
      <div class="mutedline" id="lanUrls" style="margin-top:6px"></div>
      <div class="lanrow">
        <button class="btn" id="lanPairBtn">显示配对二维码</button>
        <span class="mutedline" id="lanPairHint">手机扫码即可配对 · 10 分钟内有效</span>
      </div>
      <div id="lanQrWrap" hidden>
        <div id="lanQr"></div>
        <div class="mutedline" id="lanCode" style="flex:1;min-width:0;word-break:break-all"></div>
      </div>
      <div class="lanrow" id="lanDevRow">
        <span class="mutedline" id="lanDevSummary"></span>
        <span class="spacer"></span>
        <button class="btn" id="lanCleanBtn" hidden title="同一设备标识或同一令牌的重复记录只保留最近访问的一条，同名或同 IP 的不同设备不合并">清理重复设备</button>
      </div>
      <div id="lanDevices"></div>
    </div>
  </div>
  <div class="lanbox" id="curBox">
    <div class="lanhead">
      <span class="sectitle">Agent 指针</span>
      <span class="swlabel" id="curState">已开启</span>
      <span class="spacer"></span>
      <button class="sw" id="curSw" title="所有接入本机的 Agent 共用一根自绘指针：指哪点哪，全程不动你的系统鼠标。关掉后 /cursor/* 一律拒绝（409），覆盖层也不再画。默认开——它只画不动真光标，开着不影响你；但「本机任何程序都能让指针真点下去」这件事该有总闸。"></button>
    </div>
    <div class="mutedline" style="margin-top:6px" id="curHint">Agent 可以在屏幕上指出它要操作的位置并点击，你的鼠标不动、随时能同时用。</div>
  </div>
  <div class="wtable" id="sysWorkers"></div>
  </div>
  <div class="foot" style="border-top:0;padding:8px 0 4px">
    <button class="btn" id="sysRefresh">刷新</button>
    <button class="btn" id="sysBridge" title="一键复制安装话术：粘给任意一个正在干活的 Agent，它自己按所在宿主装好。顺便看各家装没装、进程里跑的是哪一版。">接入 Agent</button>
    <button class="btn" id="sysUpgrade" title="升级 Qoder / Qoder CN / ZCode 三家已装的插件。WorkBuddy AI / WorkBuddy 只在这里报状态：它们的市场源带自动更新，宿主自己拉新版，重启宿主生效。">升级联动插件</button>
    <button class="btn" id="sysOpenDir">打开数据目录</button>
  </div>
</div>
<div id="keymap" class="page" hidden>
  <div class="keyhead">
    <div class="scene">
      <span class="dot" id="kmDot"></span>
      <span class="scname" id="kmName"></span>
      <span class="scrule" id="kmRule"></span>
    </div>
    <select id="kmScene" title="跟随前台：切窗口自动换映射；选具体场景：固定预览这个场景"></select>
    <button class="btn" id="kmProfiles" title="直接编辑 profiles.json">高级配置</button>
    <button class="btn" id="kmReload">重新加载</button>
  </div>
  <div class="maphead"><span class="k">键位</span><span class="g">单击</span><span class="g">双击</span><span class="g">长按</span></div>
  <div class="list" id="kmList" style="margin-top:2px"></div>
  <div class="foot">
    <span class="hint" id="kmHint">点击手势格改键 · 自动保存</span>
    <span class="swlabel" title="打开后当前前台场景生效：吞掉映射键原生事件，再按映射注入；实体键盘同名键也会按映射处理；双击键的单击延迟约 0.3 秒">接管原生键</span>
)HTML") + QString::fromUtf8(R"HTML(    <button class="sw" id="kmTakeover"></button>
  </div>
</div>
<div id="apps" class="page" hidden>
  <div class="head">
    <span class="sectitle">应用启动</span>
    <span class="spacer"></span>
    <div class="apacts">
)HTML") + QString::fromUtf8(R"HTML(      <button type="button" class="iconbtn" id="apRestore" hidden title="恢复默认：显示被隐藏的内置应用" aria-label="恢复默认"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M3.5 12a8.5 8.5 0 1 0 2.5-6L3 9"/><path d="M3 3v6h6"/></svg></button>
      <button type="button" class="iconbtn" id="apRescan" title="重新扫描开始菜单" aria-label="重新扫描"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M20.5 12a8.5 8.5 0 1 1-2.5-6L21 9"/><path d="M21 3v6h-6"/></svg></button>
)HTML") + QString::fromUtf8(R"HTML(      <button type="button" class="iconbtn apedit" id="apEdit" aria-pressed="false" title="编辑应用：进入后可移除自定义应用或隐藏内置应用" aria-label="编辑应用"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="round" stroke-linejoin="round"><path d="M11 4H6.5A2.5 2.5 0 0 0 4 6.5v11A2.5 2.5 0 0 0 6.5 20h11a2.5 2.5 0 0 0 2.5-2.5V13"/><path d="M17.8 3.2a2.12 2.12 0 0 1 3 3L11 16l-4 1 1-4 9.8-9.8Z"/></svg></button>
    </div>
    <button type="button" class="iconbtn apadd" id="apAdd" title="添加应用：从开始菜单 / 桌面直接挑，或手填名字和 exe/快捷方式/网址路径" aria-label="添加应用"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round"><path d="M12 5v14M5 12h14"/></svg></button>
  </div>
  <div class="hair" style="margin-top:6px"></div>
  <div class="apnotice" id="apNotice" hidden></div>
  <div class="list" id="apList"></div>
  <div class="foot" style="flex-wrap:wrap">
    <span class="hint" id="apSummary"></span>
    <span class="swlabel" title="开着：本地识别出的「打开 xx」直接启动应用，不再贴进输入框；想把这句话原样打给 Agent，就关掉它">语音启动</span>
)HTML") + QString::fromUtf8(R"HTML(    <button class="sw" id="apVoice"></button>
    <span class="swlabel" title="开着：说「音量调到 50」「亮度暗一点」「下一首」「关屏幕」直接执行，不再贴进输入框；关机/重启/睡眠/休眠要再说一句「确认关机」这样的口令才动手">语音系统控制</span>
    <button class="sw" id="apSystem"></button>
  </div>
  <div class="apmask" id="apMask" hidden>
   <div class="apdlg" role="dialog" aria-modal="true" aria-labelledby="apDTitle">
    <div class="apdhead">
      <span class="sectitle" id="apDTitle">添加应用</span>
      <span class="spacer"></span>
      <button class="ghost" id="apDClose" title="关闭" aria-label="关闭">×</button>
    </div>
    <div class="apdbody" id="apForm">
      <div class="apsrcbar">
        <div class="aptabs">
          <button type="button" class="aptab on" data-src="startmenu" id="apTabStart">开始菜单<span class="apcount" id="apCountStart"></span></button>
          <button type="button" class="aptab" data-src="desktop" id="apTabDesktop">桌面<span class="apcount" id="apCountDesk"></span></button>
        </div>
        <div class="apsearch">
          <input class="apfilter" id="apFilter" placeholder="搜索名称或路径…" autocomplete="off" spellcheck="false">
          <button type="button" class="apclear" id="apFilterClear" title="清空筛选" aria-label="清空筛选" hidden>×</button>
        </div>
      </div>
      <div class="apsrcwrap" id="apSrcWrap">
        <div class="apsrc" id="apSrcList"></div>
        <div class="apfade"></div>
      </div>
      <div class="appicked" id="apPicked"></div>
      <div class="apgrid">
        <label class="apfield"><span class="aplabel">名称 <i>*</i></span><input id="apName" placeholder="说话用，如 OpenSquilla" autocomplete="off" spellcheck="false"><span class="aperr" id="apNameErr" hidden></span></label>
        <label class="apfield"><span class="aplabel">别名 <em>可选 · 空格分隔</em></span><input id="apAlias" placeholder="如 squilla 斯齐拉" autocomplete="off" spellcheck="false"></label>
      </div>
      <div class="apfield">
        <label class="aplabel" for="apPath">路径 <i>*</i></label>
        <div class="aprow">
          <input id="apPath" placeholder="C:\Program Files\...\app.exe" autocomplete="off" spellcheck="false">
          <button type="button" class="btn" id="apBrowse" title="在本机选一个 exe 或快捷方式">浏览…</button>
        </div>
        <span class="aperr" id="apPathErr" hidden></span>
      </div>
      <div class="apnote" id="apNote" hidden></div>
    </div>
    <div class="apdbody" id="apConfirm" hidden>
      <div class="apctext" id="apCText"></div>
      <div class="apnote" id="apCNote" hidden></div>
    </div>
    <div class="apdfoot">
      <button type="button" class="btn" id="apCancel">取消</button>
      <span class="spacer"></span>
      <button type="button" class="btn primary" id="apConfirmBtn" hidden>确认</button>
      <button type="button" class="btn primary" id="apSave" disabled>保存</button>
    </div>
   </div>
  </div>
</div>
<div id="guide" class="page" hidden>
  <div class="guide" id="guBody"></div>
</div>
<div class="foot" id="foot" style="flex-wrap:wrap">
  <span class="hint" id="hint"></span>
  <button class="btn" id="selAllVis" hidden>全选当前筛选</button>
  <button class="btn primary" id="ackBatch" hidden>✓ 标为已处理</button>
</div>
</div>
</div>
</div>
<script>
)HTML")
                         + qrLib
                         + QString::fromUtf8(R"HTML(
// 首帧的状态嵌在文档里；之后 Qt 只调 window.__setState(json) 换数据，不重载文档。
let STATE = )HTML")
                         + jsEscape(stateJson)
                         + QString::fromUtf8(R"HTML(;
let WORK = {items:[]}, WORKERS = [], EVENTS = [], now = Date.now();
// —— 会话页壳（共用组件）：dchat / chat 两个会话面共用一套 DOM 模板。
// 以前是两份手写 HTML，每给一个面加能力另一个面就要对齐一次（产物入口、
// 刷新按钮、附件条……第三次踩了）。差异全部走参数：返回键文案、placeholder、
// 发送键标签、新消息 pill、ZCode 重启按钮。绑定仍按 id 前缀进行，全不动。
const CHAT_ICONS={
 back:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M15 5 8 12l7 7"/></svg>',
 refresh:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M20.5 12a8.5 8.5 0 1 1-2.5-6L21 9"/><path d="M21 3v6h-6"/></svg>',
 folder:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M3 7.5A2 2 0 0 1 5 5.5h4l2 2.5h8a2 2 0 0 1 2 2v7.5a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2Z"/></svg>',
 attach:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M20.4 11.6 12 20a5 5 0 0 1-7-7l8.5-8.5a3.4 3.4 0 0 1 4.8 4.8L9.7 17.9a1.8 1.8 0 0 1-2.5-2.5l7.8-7.8"/></svg>',
 mic:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><rect x="9" y="2.5" width="6" height="11" rx="3" fill="currentColor" stroke="none"/><path d="M5.5 11a6.5 6.5 0 0 0 13 0M12 17.5V21"/></svg>',
 send:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 12l16-7-6.3 16-2.9-6.4L4 12Z"/></svg>',
 caret:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"><path d="m6 9 6 6 6-6"/></svg>'};
function chatShellHtml(P,o){
 o=o||{};
 const back=o.backTitle||'返回';
 return '<div class="chathead">'
  +'<button class="btn" id="'+P+'Back" title="'+back+'" aria-label="'+back+'">'+CHAT_ICONS.back+'</button>'
  +'<span class="name" id="'+P+'Title"></span>'
  +'<span class="stage" id="'+P+'Stage"></span>'
  +'<span class="spacer"></span>'
  +'<span class="time" id="'+P+'Meta"></span>'
  +'<button class="tico" id="'+P+'Refresh" title="重新读取这个会话的最新记录" aria-label="刷新记录">'+CHAT_ICONS.refresh+'</button>'
  +'<button class="tico" id="'+P+'Files" title="这个会话工作区里的产物与文件" aria-label="产物与文件">'+CHAT_ICONS.folder+'</button>'
  +'</div>'
  +'<div class="chatwrap"><div class="chatfade top"></div><div class="chatlist" id="'+P+'List"></div>'
  +'<div class="chatfade bottom"></div>'
  +(o.newPill?'<button class="newpill" id="'+P+'New" hidden>有新消息 ↓</button>':'')
  +'</div>'
  +'<div class="chatfoot">'
  +'<div class="cbar" id="'+P+'Bar" hidden><div class="cnotice" id="'+P+'Notice"></div>'
  +(o.restart?'<span class="cbar-acts"><button class="crise" id="'+P+'Restart" hidden title="ZCode 对话区不热刷新：重启宿主后打开会话即可看到派发消息全文。会中断 ZCode 里正在跑的其它轮次">重启 ZCode</button></span>':'')
  +'</div>'
  +'<div class="cbox"><div class="catts" id="'+P+'Atts" hidden></div>'
  +'<textarea id="'+P+'Text" rows="1" placeholder="'+(o.placeholder||'')+'"></textarea>'
  +'<div class="crow">'
  +'<button class="cico" id="'+P+'Attach" title="附上本机文件（不复制，直接给路径）" aria-label="附上本机文件">'+CHAT_ICONS.attach+'</button>'
  +'<button class="cico cmic" id="'+P+'Mic" title="语音输入：点击开始说话，再点结束；识别文字填入输入框" aria-label="语音输入">'+CHAT_ICONS.mic+'</button>'
  +'<button class="modelchip" id="'+P+'ModelChip" hidden><b id="'+P+'ModelLabel">选择模型</b><span class="lvl" id="'+P+'ModelLvl" hidden></span><span class="caret">'+CHAT_ICONS.caret+'</span></button>'
  +'<span class="chint" id="'+P+'Hint">Enter 发送 · Shift+Enter 换行</span>'
  +'<span class="cchars" id="'+P+'Chars" hidden></span>'
  +'<button class="csend" id="'+P+'Send" data-label="'+(o.sendLabel||'发送')+'" aria-label="'+(o.sendLabel||'发送')+'" title="'+(o.sendLabel||'发送')+'">'+CHAT_ICONS.send+'</button>'
  +'</div></div>'
  +'<div class="mpanel" id="'+P+'ModelPanel" hidden>'
  +'<button class="mpback" id="'+P+'MpBack">‹ 上一步</button>'
  +'<div class="mplist" id="'+P+'MpList"></div>'
  +'<div class="mpthought" id="'+P+'MpThought" hidden>'
  +'<div class="trow"><span class="tkey">思考强度</span><b id="'+P+'MpTVal">默认</b></div>'
  +'<div class="mpchips" id="'+P+'MpChips"></div>'
  +'</div>'
  +'<button class="mpcommit" id="'+P+'MpCommit" hidden>设为当前模型</button>'
  +'<div class="mpfoot" id="'+P+'MpFoot">管理模型</div>'
  +'</div></div>';
}
document.getElementById('dchat').innerHTML=chatShellHtml('dchat',
 {backTitle:'回到派发列表',placeholder:'写一句任务，派到这个会话…',sendLabel:'派发'});
document.getElementById('chat').innerHTML=chatShellHtml('chat',
 {backTitle:'回到待办列表',placeholder:'派回这条会话的指令，回执到了转进行中…',
  sendLabel:'发送',newPill:true,restart:true});
// 语音按钮：走主窗一次性草稿捕获，文字只进对应会话输入框草稿（不粘贴前台/不直发）。
window.__draftTarget='';
function syncAgentMics(recOverride){
  const dt=window.__draftTarget||'';
  const rec=recOverride!==undefined?!!recOverride:!!(HEADER && HEADER.recording);
  ['dchat','chat'].forEach(p=>{
    const b=$(p+'Mic'); if(!b) return;
    const ta=$(p+'Text');
    b.disabled=!!(ta && ta.disabled);
    const on=rec && dt===p;
    b.classList.toggle('rec',on);
    const tip=on?'录音中，点击结束并填入输入框':'语音输入：点击开始说话，再点结束；识别文字填入输入框';
    if(b.title!==tip)b.title=tip;
  });
}
window.__voiceDraft=function(o){
  if(!o||!o.target)return;
  window.__draftTarget='';
  const ta=$(o.target+'Text');
  if(ta){
    const cur=ta.value||'';
    const sep=(cur && !/\s$/.test(cur))?' ':'';
    ta.value=cur+sep+(o.text||'');
    ta.dispatchEvent(new Event('input',{bubbles:true}));
    try{ta.focus();ta.setSelectionRange(ta.value.length,ta.value.length);}catch(e){}
    if(typeof cSync==='function')cSync(o.target);
  }
  syncAgentMics();
};

const COLOR = {'needs-me':'var(--pending)','review':'var(--ok)','working':'var(--info)'};
// 会话行删除图标：线性垃圾桶，和待办行 .icobtn、顶栏 .tico 同一笔触
// （1.8 描边、圆角端点），不额外引入字形/字体依赖。
const DEL_ICON='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M4 6.6h16"/><path d="M9.2 6.6V4.9a1.3 1.3 0 0 1 1.3-1.3h3a1.3 1.3 0 0 1 1.3 1.3v1.7"/><path d="M6.6 6.6 7.5 19a1.6 1.6 0 0 0 1.6 1.5h5.8A1.6 1.6 0 0 0 16.5 19l.9-12.4"/><path d="M10.3 10.2v6.1M13.7 10.2v6.1"/></svg>';
// 事件按 kind 上色，和 Qt 侧 appendEvent 同一套：错误红、听写/系统命令绿、
// 状态灰（muted token）、其余（按键等）用 text.dim。阶段色一样两边硬编码同值。
const EVCOLOR = {error:'var(--danger)',voice:'var(--ok)',system:'var(--ok)',status:'var(--muted)'};
let evSeen = 0;
let SYSTEM = {}, KEYMAP = {}, APPS = {}, GUIDE = {};
// 应用页：普通态点卡即启动，不出现删除入口；进「编辑」态才显示 × 且点卡不启动。
let APPS_EDITING = false;
const AP_ICON_EDIT = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="round" stroke-linejoin="round"><path d="M11 4H6.5A2.5 2.5 0 0 0 4 6.5v11A2.5 2.5 0 0 0 6.5 20h11a2.5 2.5 0 0 0 2.5-2.5V13"/><path d="M17.8 3.2a2.12 2.12 0 0 1 3 3L11 16l-4 1 1-4 9.8-9.8Z"/></svg>';
const AP_ICON_DONE = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"><path d="M4.5 12.5l5 5L19.5 6.5"/></svg>';
let HEADER = {}, LEFT = {};
const LABEL = {'needs-me':'等你处理','review':'待验收','working':'进行中'};
// 页签顺序：首页固定「待我处理」；前三个（待我处理/派发/应用）与手机底部导航一致；
// 按键映射紧随左栏遥控器，系统/事件流为状态与排查，使用引导收尾。切换一律按 key。
const TABS = [
  {key:'work',name:'待我处理'},
  {key:'dispatch',name:'派发'},
  {key:'apps',name:'应用'},
  {key:'keymap',name:'按键映射'},
  {key:'system',name:'系统'},
  {key:'events',name:'事件流'},
  {key:'guide',name:'使用引导'}
];
function loadSortPref(){try{const v=localStorage.getItem('workSortMode');
  return ['priority','updated','waiting'].includes(v)?v:'priority';}catch(e){return 'priority';}}
let activeTab = 'work', selected = '', filterExe = '', filterStage = 'all', sortMode = loadSortPref();
let multiMode = false; const multiSel = new Set();  // 待办多选批量销账
let DSP=null,DSP_LOADING=false,DSP_AT=0,DSP_SELECTED='',DSP_SIG='',DSP_TIMER=null;
let DSP_NEW=false,DSP_CLEAN=false,DSP_DELETING=false,DSP_NOTICE_TIMER=null;
// 回收站（Magpie 口径：删除=入站可恢复，彻底删除只认用户在回收站里的明确点击）。
let DSP_TRASH=null,DSP_TRASH_OPEN=false,DSP_TRASH_BUSY=false,DSP_TRASH_ASK='';
const DSP_GROUP_STATE=new Map();
const DSP_DEL_SEL=new Set();
let DSCHAT=null,dchatOpen=false,dchatMsgs=[],dchatIds=new Set(),dchatTotal=0,
    dchatHasMore=false,dchatLoading=false,dchatKey='',DCHAT_PENDING='',
    DCHAT_REFRESHING=false,dchatLive=null,DCHAT_ECHO='';
const $ = id => document.getElementById(id);
// CSS 变量名 → token 名，和 style.qss 里的 @token@ 同名；缺项保持 :root 的兜底值。
// 颜色解析/合成：只认 #rgb(a) 与 rgb(a)()，够了——主题 token 就这两种写法。
function rgbaOf(v){
  if(!v)return null;
  const s=String(v).trim();
  let m=/^#([0-9a-f]{3,8})$/i.exec(s);
  if(m){
    let h=m[1];
    if(h.length===3||h.length===4)h=h.split('').map(c=>c+c).join('');
    // 每个通道两位十六进制，下标是 i*2。以前写成 i（字符位置），#121722 会被
    // 读成 18,33,23——深色主题的面板底色一直是错的（偏绿），只是足够暗没人
    // 发现（2026-12-13 在手机页同一段代码的 dark 截图里撞见）。两页同改。
    const p=i=>h.length>i*2?parseInt(h.substr(i*2,2),16):255;
    return [p(0),p(1),p(2),p(3)/255];
  }
  m=/^rgba?\(([^)]+)\)$/i.exec(s);
  if(m){
    const p=m[1].split(',').map(x=>parseFloat(x));
    if(p.length>=3)return [p[0],p[1],p[2],p.length>3?p[3]:1];
  }
  return null;
}
// 把半透明的卡片色合成到一个不透明底上，得到同色系但实心的面板色。
// 底**只能**用同色系的 card.bg2，或按卡片自身亮度挑的中性色（偏亮给白、
// 偏暗给深灰）。绝对不要用主题的 bg：插画主题的 bg 是插画主色（粉紫/青绿），
// 拿它当底会把面板整个染成那个颜色（用户 2026-11-18：「怎么是紫色」，
// 实测白卡片 rgba(255,255,255,.388) 合成了 rgb(248,137,249)）。
function panelSolid(t){
  const card=rgbaOf(t['card.bg']);
  if(!card)return '';
  if(card[3]>=0.999)return 'rgb('+(card[0]|0)+','+(card[1]|0)+','+(card[2]|0)+')';
  let base=rgbaOf(t['card.bg2']);
  if(!base||base[3]<0.999){
    const lum=card[0]*0.299+card[1]*0.587+card[2]*0.114;
    base=lum>140?[255,255,255,1]:[18,23,34,1];
  }
  const a=Math.max(0,Math.min(1,card[3]));
  const mix=i=>Math.round(card[i]*a+base[i]*(1-a));
  return 'rgb('+mix(0)+','+mix(1)+','+mix(2)+')';
}
// 直接把实色写进面板元素的 style。比走 CSS 变量稳：变量万一没生效，面板就
// 退回半透明，而 WebView2 里半透明区域合成出来是洋红（用户看到一块品红）。
function setPanelSolid(panel){
  document.querySelectorAll('.mpanel').forEach(el=>{
    el.style.background = panel || '';
  });
}
const TOKENS = {'--bg':'bg','--surface':'card.bg','--surface2':'card.bg2',
  '--text':'text','--text-soft':'text.soft','--text-dim':'text.dim',
  '--muted':'muted','--muted2':'muted.2','--ghost':'ghost','--faint':'faint',
  '--line':'line','--raised':'raised','--accent':'accent',
  '--accent-hover':'accent.hover','--on-accent':'on.accent','--danger':'danger',
  '--warn':'warn','--ok':'ok','--pending':'pending','--info':'info','--w6':'w6','--w8':'w8','--w10':'w10','--w14':'w14',
  '--w16':'w16','--w18':'w18','--w30':'w30','--a26':'a26','--a36':'a36',
  '--a64':'a64'};
function applyTheme(t){
  const s = document.documentElement.style;
  Object.keys(TOKENS).forEach(v=>{if(t[TOKENS[v]]) s.setProperty(v,t[TOKENS[v]]);});
  // 上浮面板（模型列表/电脑文件）要用实色：美术主题的 card.bg 是半透明
  // rgba(8,12,20,.22)，当背景用会透出底下的聊天气泡，字直接糊在一起
  // （用户 2026-11-18 反馈"切换模型背景是透明的看不清"）。
  const panel = panelSolid(t);
  if(panel) s.setProperty('--panel', panel);
  setPanelSolid(panel);
  // 原生控件（select 展开层/滚动条/输入框）跟随主题明暗：按面板实测亮度切
  // color-scheme，深色主题下不会再弹出系统白底浅字的下拉列表。
  const pcol = rgbaOf(panel || t['card.bg'] || t.bg);
  if(pcol){
    const lum = pcol[0]*0.299 + pcol[1]*0.587 + pcol[2]*0.114;
    s.colorScheme = lum > 140 ? 'light' : 'dark';
  }
)HTML") + QString::fromUtf8(R"HTML(  // 下拉选中/悬停高亮：把主题强调色按透明度合到实色面板上，得到**实色**高亮
  // （原生 option 在 WebView2 里叠加半透明底不可靠，且要保证文字对比度）。
  const hiSrc = rgbaOf(t.a36 || t.a26 || t.accent);
  if(pcol && hiSrc){
    const hiA = Math.max(0.18, Math.min(0.42, hiSrc[3] || 0.28));
    const mixCh = i => Math.round(hiSrc[i]*hiA + pcol[i]*(1-hiA));
    s.setProperty('--option-hi',
      'rgb('+mixCh(0)+','+mixCh(1)+','+mixCh(2)+')');
  }
  // 字号倍率：和 ThemeManager::scaledPx 同一套算法（四舍五入到整像素、下限 7px），
  // 否则 QSS 缩了、这一页还是老尺寸，一眼看出不齐。
  const fs = t.fontScale || 1;
  [10,11,12,13].forEach(n=>s.setProperty('--f'+n, Math.max(7, Math.round(n*fs))+'px'));
  // 底必须由页面自己画满：透明透出来的是桌面，不是主窗背景（实测）。
  // 美术主题两层——插画 + 压暗纱（浅色是白纱、深色是黑纱，Qt 侧同一公式）；
  // classic 没有插画，就是主题纯色底。
  const b = document.body.style;
  b.backgroundColor = t.bg || 'var(--bg)';
  if (t.image) {
    const veil = t.veil || 'transparent';
    b.backgroundImage = 'linear-gradient('+veil+','+veil+'), url("'+t.image+'")';
    b.backgroundSize = 'cover, cover';
    b.backgroundPosition = 'center, center';
  } else {
    b.backgroundImage = 'none';
  }
}
function base(p){const t=(p||'').replace(/[\/\\]+$/,'');
  const i=Math.max(t.lastIndexOf('/'),t.lastIndexOf('\\'));return i<0?t:t.slice(i+1);}
function where(it){if(!it.session_id) return '未关联会话';
  const b=base(it.project);
  if(b!=='.'&&b!=='..'&&b) return b;
)HTML") + QString::fromUtf8(R"HTML(  // 项目缺失时退会话标题（DSH 投影缓存补的），再退短 id——与 Qt 侧同口径。
  if(it.session_title) return it.session_title;
  return '会话 '+String(it.session_id).slice(0,8);}
)HTML") + QString::fromUtf8(R"HTML(// 同宿主同项目重名时才补会话身份：优先标题（截 12 字），没标题才退短 id。
// WHERE_HITS 在 render 里按可见行数一遍，避免每行各数一遍。
let WHERE_HITS={};
function agentName(it){return it.title||
  ((WORKERS.find(w=>w.exe===it.agent_exe)||{}).name||'');}
function whereLabel(it){
  let w=where(it);
  if(!it.session_id||w.indexOf('会话 ')===0||w==='未关联会话') return w;
  if((WHERE_HITS[agentName(it)+'|'+w]||0)>1){
    if(it.session_title&&w!==it.session_title){
      const t=it.session_title;
      w+=' · '+(t.length>12?t.slice(0,12)+'…':t);
    }else{
      w+=' · '+String(it.session_id).slice(0,6);
    }
  }
  return w;
}
function waitText(it){if(!it.attention_since) return '';
  const secs=(now-Date.parse(it.attention_since))/1000;
  if(!(secs>=600)) return '';const m=secs/60;
  if(m<60) return ' · 等 '+Math.floor(m)+' 分';
  if(m<1440) return ' · 等 '+Math.floor(m/60)+' 小时';
  return ' · 等 '+Math.floor(m/1440)+' 天';}
)HTML") + QString::fromUtf8(R"HTML(function isStale(it){return it.stage==='working' && it.updated_at &&
  (now-Date.parse(it.updated_at))>1800000;}
// 静默时长：把「30 分钟没动静」直接写进标签，用户不用猜「状态待确认」是
// 在等谁。超一天给「静默 N 天」，读得出量级。
function staleText(it){
  const t=Date.parse(it.updated_at||'');
  if(isNaN(t)) return '状态待确认';
  const m=Math.floor((now-t)/60000);
  if(m<60) return '静默 '+m+' 分';
  if(m<1440) return '静默 '+Math.floor(m/60)+' 小时';
  return '静默 '+Math.floor(m/1440)+' 天';
}
// ISO(UTC) → 本地 HH:mm：updated_at/last_event_at 是带 Z 的 UTC 串，直接
// slice(11,16) 抠出来的是 UTC 钟点（本机 UTC+8，17:40 的活会显示成 09:40，
// 被当成早上没动的旧账）。排序和「等 X 分」用的是绝对时刻，不受影响。
function hhmm(iso){const t=Date.parse(iso||'');if(isNaN(t)) return '';
  const d=new Date(t);
  return String(d.getHours()).padStart(2,'0')+':'+String(d.getMinutes()).padStart(2,'0');}
// 设备列表的时间：今天只给 HH:mm，跨天补上 M/D，免得只看到一个钟点分不清哪天配的。
function hhmmD(iso){const t=Date.parse(iso||'');if(isNaN(t)) return '—';
  const d=new Date(t),n=new Date();
  const hm=String(d.getHours()).padStart(2,'0')+':'+String(d.getMinutes()).padStart(2,'0');
  return d.toDateString()===n.toDateString()?hm:(d.getMonth()+1)+'/'+d.getDate()+' '+hm;}

function rank(s){return s==='needs-me'?0:s==='review'?1:s==='working'?2:3;}
// 必须 post 对象：postMessage(JSON.stringify(obj)) 传的是字符串，
// C++ 侧 get_WebMessageAsJson 拿到的是带引号的字符串字面量，.object() 解出空，
// 点击就静默失效（实测踩过）。
function post(cmd,id){window.chrome.webview.postMessage(
  id?{cmd:cmd,id:id}:{cmd:cmd});}
// 带附加字段的动作（改键、开关、场景…）走这个；同样必须 post 对象。
function postObj(obj){window.chrome.webview.postMessage(obj);}
function workerItems(){return (WORK.items||[]).filter(i=>!i.done).filter(i=>{
  if(!filterExe) return true;
  return (i.agent_exe||'').toLowerCase()===filterExe.toLowerCase() ||
         (i.title||'').toLowerCase()===(WORKERS.find(w=>w.exe===filterExe)||{}).name?.toLowerCase();
});}
function visible(){
  return workerItems().filter(i=>filterStage==='all'||i.stage===filterStage);
}
function sortWorkList(list,mode){
  return list.sort((a,b)=>{
    const ua=Date.parse(a.updated_at||0),ub=Date.parse(b.updated_at||0);
    if(mode==='updated')return ub-ua||rank(a.stage)-rank(b.stage);
    if(mode==='waiting'){
      const ra=rank(a.stage)<=1?0:1,rb=rank(b.stage)<=1?0:1;
      if(ra!==rb)return ra-rb;
      if(ra===0){
        const wa=Date.parse(a.attention_since||a.updated_at||0);
        const wb=Date.parse(b.attention_since||b.updated_at||0);
        if(wa!==wb)return wa-wb;
      }
      return ub-ua;
    }
    if(rank(a.stage)!==rank(b.stage)) return rank(a.stage)-rank(b.stage);
    if(rank(a.stage)<=1){
      const wa=Date.parse(a.attention_since||a.updated_at||0);
      const wb=Date.parse(b.attention_since||b.updated_at||0);
      if(wa!==wb) return wa-wb;}
    return ub-ua;
  });
}
function sorted(){return sortWorkList(visible(),sortMode);}
function stageColor(it){
  return isStale(it)?'var(--muted)':(COLOR[it.stage]||'var(--muted)');}
function stageLabel(it){
  return isStale(it)?staleText(it):(LABEL[it.stage]||'待办');}
function renderTabs(){
  const el=$('tabs');
  // 只建一次，之后原地改状态：5 秒一次的刷新若在按下/松开之间重建 DOM，
  // 这次点击就落在被替换掉的节点上，丢一次（实测偶尔点页签没反应）。
  if(el.children.length!==TABS.length){
    el.replaceChildren();
    TABS.forEach(t=>{
      const b=document.createElement('button');
      b.type='button';b.className='tab';b.dataset.tabKey=t.key;
      b.textContent=t.name;
      b.addEventListener('click',()=>{
        activeTab=t.key;render();
        b.scrollIntoView({block:'nearest',inline:'nearest'});
      });
      el.append(b);});
  }
  TABS.forEach((t,i)=>{
    const b=el.children[i];
    const on=t.key===activeTab;
    b.classList.toggle('active',on);
    b.setAttribute('aria-pressed',String(on));
    let c=b.querySelector('.count');
    if(t.key==='work'&&WORK.attention_count){
      if(!c){c=document.createElement('span');c.className='count';b.append(c);}
      c.textContent=WORK.attention_count;
    }else if(c){c.remove();}
  });
}
// 阶段筛选分段按钮：数量常驻（含 0），位置固定不跳动，点击即筛选。
function renderChips(){
  const el=$('chips');
  const defs=[['all','','全部'],['needs-me','var(--pending)','待处理'],
              ['review','var(--ok)','待验收'],['working','var(--info)','进行中']];
  if(el.children.length!==defs.length){
    el.replaceChildren();
    defs.forEach(([key,color,label])=>{
      const b=document.createElement('button');
      b.type='button';b.className='fbtn';b.dataset.stage=key;
      if(color){const d=document.createElement('span');d.className='fdot';
        d.style.background=color;b.append(d);}
      const t=document.createElement('span');t.textContent=label;
      const n=document.createElement('span');n.className='n';
      b.append(t,n);
      b.onclick=()=>{
        if(filterStage===key)return;
        filterStage=key;multiSel.clear();render();
      };
      el.append(b);
    });
  }
  const rows=workerItems();
  defs.forEach(([key],i)=>{
    const b=el.children[i];
    const n=key==='all'?rows.length:rows.filter(r=>r.stage===key).length;
    b.classList.toggle('on',filterStage===key);
    b.setAttribute('aria-pressed',String(filterStage===key));
    b.querySelector('.n').textContent=String(n);
  });
}
function renderFilter(){
  const sel=$('filter'); sel.replaceChildren();
  const all=document.createElement('option');all.value='';all.textContent='全部 Worker';
  sel.append(all);
  WORKERS.filter(w=>w.alive).forEach(w=>{
    const o=document.createElement('option');o.value=w.exe;o.textContent=w.name;
    sel.append(o);});
  sel.value=filterExe;
  sel.onchange=()=>{filterExe=sel.value;multiSel.clear();render();};
}
function renderHealth(){
  const h=STATE.health||{};
  const ok=!!h.bridge;
  const n=WORKERS.filter(w=>w.alive).length;
  const last=hhmm(h.last_event_at);
  $('health').innerHTML='<span style="color:'+(ok?'var(--ok)':'var(--pending)')+'">●</span> '+
    '<span>'+(ok?'桥接正常':'桥接未启动')+' · '+n+' 个 Worker'+
    (last?' · 最近 '+last:'')+'</span><span class="spacer"></span>'+
    '<span class="total" id="total"></span>';
}
// 回复正文开头常带「Agent名：」前缀（stop 提醒拼的），行首已有 Agent 名，
// 剥掉免得一行里同一名字出现两遍（用户 2026-11-16，与手机端同款）。
function stripAgentPrefix(msg,title){
  const t=String(title||'');const s=String(msg||'');
  if(!t) return s;
  if(s.startsWith(t+'：')) return s.slice(t.length+1);
  if(s.startsWith(t+': ')) return s.slice(t.length+2);
  if(s.startsWith(t+':')) return s.slice(t.length+1);
  return s;
}
function row(it){
  const el=document.createElement('div');
  el.className='row'+(it.id===selected?' sel':'')+
    (multiMode&&multiSel.has(it.id)?' msel':'');
  const bar=document.createElement('div');bar.className='bar';
  bar.style.background=stageColor(it);
  const l1=document.createElement('div');l1.className='l1';
  const name=document.createElement('span');name.className='name';name.textContent=it.title||'';
  const stage=document.createElement('span');stage.className='stage';
  stage.style.color=stageColor(it);stage.textContent=stageLabel(it);
  const wh=document.createElement('span');wh.className='where';wh.textContent=whereLabel(it);
  const time=document.createElement('span');time.className='time';
  time.textContent=hhmm(it.updated_at)+waitText(it);
  l1.append(name,stage,wh,time);
  const l2=document.createElement('div');l2.className='l2';
  l2.textContent=stripAgentPrefix(it.message,it.title);
  el.append(bar,l1,l2);
  // 单击进聊天页（打开即最新记录）；回到 Agent 走行内 ↗ 图标。多选模式下点击改为
  // 勾选/取消，进聊天先点「完成」退回单选。
  el.addEventListener('click',()=>{
    if(multiMode){
      if(multiSel.has(it.id)) multiSel.delete(it.id); else multiSel.add(it.id);
      el.classList.toggle('msel',multiSel.has(it.id));
      renderFoot();
      return;
    }
    selected=it.id;postObj({cmd:'chatOpen',id:it.id});
  });
  // 行内图标按钮：回到 Agent / 标为已处理（去文字，图标 + tooltip）。
  // stopPropagation：别把这次点击变成进聊天页。
  const acts=document.createElement('div');acts.className='rowacts';
  const raiseB=document.createElement('button');raiseB.className='icobtn';
  // 「回到 Agent」= 箭头进窗口（不是外链的「方框 + 往外的箭头」：那是「在浏览器
  // 里打开」的语义）。框里加一条横贯的标题栏，16px 下才读得出是「某个应用的
  // 窗口」而不是空白方块；箭头尖和框留 0.4 单位缝，贴住会糊成一团（8x 样张比对）。
  raiseB.innerHTML='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"><rect x="9.4" y="4.2" width="10.6" height="15.6" rx="2.6"/><path d="M9.4 8.8h10.6"/><path d="M2.6 12h6.2"/><path d="M5.8 9.2L9 12l-3.2 2.8"/></svg>';
  raiseB.title='回到 Agent（没开着会先启动宿主）';
  raiseB.setAttribute('aria-label','回到 Agent');
  raiseB.onclick=(e)=>{e.stopPropagation();
    const dd=STATE.dispatch||{};
    post((dd.noticeId===it.id && dd.noticeExe==='ZCode.exe')?'raiseZcode':'open',it.id);};
  const ackB=document.createElement('button');ackB.className='icobtn ack';
  ackB.innerHTML='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M5.2 12.4l4.3 4.3L18.8 7.5"/></svg>';
  ackB.title='标为已处理';
  ackB.setAttribute('aria-label','标为已处理');
  ackB.onclick=(e)=>{e.stopPropagation();post('ack',it.id);};
  acts.append(raiseB,ackB);
  el.append(acts);
  return el;
}
function renderFoot(){
  const selItem=(WORK.items||[]).find(i=>i.id===selected && !i.done);
  const d=STATE.dispatch||{};
  // 通知只跟当次派发的那张卡走，别把上一条的拒绝原因挂在新选中的卡下面。
  const notice=(d.noticeId && d.noticeId!==selected)?'':(d.notice||'');
  // ZCode 派发通知态：对话区要重启才可见，行内「回到 Agent」改走聚焦不销账
  // （raiseZcode），Enter 同款。
  const zcodeNotice=!!(selItem && notice && d.noticeExe==='ZCode.exe');
  window.ZC_NOTICE=zcodeNotice;
  $('multi').textContent=multiMode?'完成':'多选';
  if(multiMode){
    // 多选模式：只针对当前筛选可见项批量销账，避免误销被筛掉的卡。
    const vis=visible().filter(i=>!i.done);
    const allSel=vis.length>0&&vis.every(i=>multiSel.has(i.id));
    $('selAllVis').hidden=false;
    $('selAllVis').textContent=allSel?'全不选':'全选当前筛选';
    $('hint').textContent='勾选待办，一次性标为已处理 · 当前筛选 '+vis.length+' 条 · 已选 '+multiSel.size+' 条';
    $('hint').style.color='';
    $('ackBatch').hidden=multiSel.size===0;
    $('ackBatch').textContent='✓ 标为已处理（'+multiSel.size+'）';
    return;
  }
  $('selAllVis').hidden=true;
  $('ackBatch').hidden=true;
  // 通知顶掉键位提示占头行：状态比键位值钱，别两行都挤在脚部。
  $('hint').textContent=notice||(selItem
    ? '点击待办进聊天 · 行内图标回到/销账 · Delete 标为已处理'
    : '点击待办进聊天页 · 行内图标回到/销账');
  $('hint').style.color=notice?'var(--text-dim)':'';
}
function renderEvents(){
  $('evCount').textContent=EVENTS.length+' 条';
  $('evEmpty').hidden=EVENTS.length>0;
  const list=$('evList');
  list.hidden=EVENTS.length===0;
  const keep=list.scrollTop;
  // 和 Qt 的 scrollToBottom 一致：来了新事件就滚到底；条数没变的刷新
  // （换主题、别的页签动静）不动滚动位置。
  const grew=EVENTS.length>evSeen;
  list.replaceChildren();
  EVENTS.forEach(ev=>{
    const d=document.createElement('div');
    d.className='ev';
    d.style.color=EVCOLOR[ev.kind]||'var(--text-dim)';
    d.textContent=ev.text||'';
    list.append(d);
  });
  list.scrollTop=grew?list.scrollHeight:keep;
  evSeen=EVENTS.length;
}
function renderSystem(){
  const s=SYSTEM||{};
  const el=$('sysLines'); el.replaceChildren();
  ['bridge','uptime','last','spool'].forEach(k=>{
    const d=document.createElement('div'); d.textContent=s[k]||''; el.append(d);});
  const pl=document.createElement('div'); pl.textContent=s.plugin||'';
  pl.title=s.pluginTip||''; el.append(pl);
  const pr=document.createElement('div'); pr.textContent=s.problems||'';
  if(!s.problemsOk) pr.style.color='var(--pending)'; el.append(pr);
  const t=$('sysWorkers'); t.replaceChildren();
  const head=document.createElement('div'); head.className='wrow head';
  ['Worker','状态','待你','待验收','进行中','最近'].forEach(x=>{
    const c=document.createElement('span'); c.textContent=x; head.append(c);});
  t.append(head);
  (s.workers||[]).forEach(w=>{
    const row=document.createElement('div'); row.className='wrow';
    const n=document.createElement('span'); n.textContent=w.name||'';
    if(w.foreground) n.className='wfg';
    const st=document.createElement('span'); st.textContent=w.state||'';
    const a=document.createElement('span'); a.textContent=w.needs||0;
    const b=document.createElement('span'); b.textContent=w.review||0;
)HTML") + QString::fromUtf8(R"HTML(    const c=document.createElement('span'); c.textContent=w.working||0;
    const d=document.createElement('span'); d.textContent=w.last||'—';
    row.append(n,st,a,b,c,d); t.append(row);});
)HTML") + QString::fromUtf8(R"HTML(  renderLan(s.lan||{});
  renderCursor(s.cursor||{});
}
// Agent 指针总开关：默认开。关掉后 /cursor/* 一律 409（原生端判据），
// 这里只是把开关状态画出来 + 发 cursorToggle。
function renderCursor(c){
  const sw=$('curSw');
  const on=c.enabled!==false;   // 缺省当开：老原生端没有这个字段
  sw.classList.toggle('on',on);
  sw.onclick=()=>postObj({cmd:'cursorToggle',on:!on});
  $('curState').textContent=on?'已开启':'已关闭';
  $('curHint').textContent=on
    ?'Agent 可以在屏幕上指出它要操作的位置并点击，你的鼠标不动、随时能同时用。'
    :'已关闭：Agent 调 /cursor/* 会被拒绝。开着只画一根自绘指针，不会移动你的鼠标。';
}
// 手机访问卡片：开关/网址/配对二维码/设备吊销。配对码只在这张卡里出现，
// 不下发手机（/m/state 里没有 lan 块）。二维码内容 = 首个 LAN 网址 + #pair=码。
function renderLan(l){
  const sw=$('lanSw');
)HTML") + QString::fromUtf8(R"HTML(  sw.classList.toggle('on',!!l.enabled);
  sw.onclick=()=>postObj({cmd:'lanToggle',on:!l.enabled});
  $('lanState').textContent=l.running?('监听中 · 端口 '+(l.port||45916))
    :(l.enabled?'启动失败（端口被占）':'已关闭');
  $('lanBody').hidden=!l.enabled;
  if(!l.enabled) return;
  const urls=l.urls||[];
  const lu=$('lanUrls');lu.replaceChildren();
  if(!urls.length){lu.textContent='找不到局域网 IPv4 地址（检查网卡）';}
  else{
    // 多网卡都列出来让人挑；192.168（家用 WiFi）标「推荐」，手机一般用这个。
    lu.append('手机浏览器打开：');
    urls.forEach((u,i)=>{
      if(i)lu.append('  ·  ');
      const s=document.createElement('span');s.textContent=u;
      if(u.indexOf('://192.168.')>=0){s.style.color='var(--ok)';
        const b=document.createElement('span');b.textContent='（推荐）';
        b.style.color='var(--ok)';lu.append(s,b);}
      else{lu.append(s);}
    });
  }
  const p=l.pairing||{};
  $('lanPairBtn').textContent=p.active?'收起二维码':'显示配对二维码';
  $('lanPairBtn').onclick=()=>postObj({cmd:p.active?'lanPairEnd':'lanPair'});
  $('lanPairHint').textContent=l.running?'手机扫码即可配对 · 10 分钟内有效'
    :'先解决端口占用，再配对';
  const wrap=$('lanQrWrap');
  if(p.active&&urls.length&&typeof qrcode==='function'){
    wrap.hidden=false;
    const sig=p.code+'|'+urls[0];
    if($('lanQr').dataset.sig!==sig){
      $('lanQr').dataset.sig=sig;
      try{
        const qr=qrcode(0,'M');
        // 配对词是中文：fragment 用 percent 编码成纯 ASCII，二维码不必处理 UTF-8，
        // 手机页 decodeURIComponent 还原（hex 回退码也兼容）。
        qr.addData(urls[0]+'#pair='+encodeURIComponent(p.code));
        qr.make();
        $('lanQr').innerHTML=qr.createSvgTag(4,8);
      }catch(e){$('lanQr').textContent='二维码生成失败：'+e;}
    }
    $('lanCode').textContent='配对词 '+p.code+'（扫不了可在手机页手动输入）';
  }else{
    wrap.hidden=true;$('lanQr').dataset.sig='';
  }
  const devs=l.devices||[];
  // 只按同一 deviceId / 有效令牌统计（服务端口径），同名或同 IP 不算重复。
  const dupCount=Number(l.duplicateCount)||0;
  $('lanDevSummary').textContent=devs.length
    ?('已配对 '+devs.length+' 台'+(dupCount?('（重复 '+dupCount+' 条）'):'')):'';
  const clean=$('lanCleanBtn');
  clean.hidden=dupCount<=0;
  clean.textContent=dupCount?('清理重复设备（'+dupCount+'）'):'清理重复设备';
  clean.onclick=()=>postObj({cmd:'lanDedupe'});
  const dv=$('lanDevices');dv.replaceChildren();
  devs.forEach(d=>{
    const row=document.createElement('div');row.className='landev';
    const n=document.createElement('span');n.className='dn';n.textContent=d.name||'手机';
    const m=document.createElement('span');m.className='dm';
    m.textContent='配对 '+hhmmD(d.pairedAt)+' · 最近 '+hhmmD(d.lastSeen)
      +(d.ip?' · IP '+d.ip:'')+(d.id?' · 编号 '+String(d.id).slice(0,6):'');
    m.title='首次配对 '+(d.pairedAt||'—')+' · 最近访问 '+(d.lastSeen||'—')
      +(d.ip?' · IP '+d.ip:'')+(d.id?' · 设备编号 '+d.id:'');
    const rev=document.createElement('button');rev.className='btn';
    rev.textContent='吊销';rev.style.padding='2px 8px';
    rev.title='吊销后这台手机的令牌立即失效，要重新配对';
    rev.onclick=()=>postObj({cmd:'lanRevoke',id:d.id});
    row.append(n,m,rev);dv.append(row);
  });
  if(!devs.length){
    const none=document.createElement('div');none.className='mutedline';
    none.textContent='还没有配对过的手机';dv.append(none);
  }
}
function renderKeymap(){
  const k=KEYMAP||{};
  // 场景行：跟随前台绿点、固定场景黄点（和 Qt refreshScene 同色）。
  $('kmDot').style.background = k.pinned ? 'var(--warn)' : 'var(--ok)';
  $('kmName').textContent = k.sceneName||'—';
  $('kmRule').textContent = k.sceneRule||'';
  $('kmRule').title = k.sceneRuleTip||'';
  // 场景下拉只在选项真的变了时重建：每 5 秒一次的刷新不该把正开着的下拉关掉。
  const sel=$('kmScene');
  const sig=(k.pinned||'')+'|'+((k.scenes||[]).join(','));
  if(sel.dataset.sig!==sig){
    sel.dataset.sig=sig;
    sel.replaceChildren();
    const auto=document.createElement('option'); auto.value='';
    auto.textContent='跟随前台'; sel.append(auto);
    (k.scenes||[]).forEach(n=>{
      const o=document.createElement('option'); o.value=n; o.textContent=n;
      sel.append(o);});
    sel.onchange=()=>postObj({cmd:'keyScene',name:sel.value});
  }
  sel.value=k.pinned||'';
  const list=$('kmList'); const keep=list.scrollTop; list.replaceChildren();
  (k.groups||[]).forEach(g=>{
    const t=document.createElement('div'); t.className='mapgtitle';
    const l=document.createElement('span'); l.textContent=g.title||'';
    const h=document.createElement('span'); h.className='hair2';
    t.append(l,h); list.append(t);
    (g.rows||[]).forEach(r=>{
      const row=document.createElement('div');
      row.className='keyrow'+(r.vk===k.selected?' sel':'');
      const kc=document.createElement('div'); kc.className='keycell';
      const gph=document.createElement('span'); gph.className='glyph';
      gph.textContent=r.glyph||'';
      const kn=document.createElement('span'); kn.className='kname';
      kn.textContent=r.name||'';
      kc.append(gph,kn);
      kc.onclick=()=>postObj({cmd:'keySelect',vk:r.vk});
      row.append(kc);
      [['single'],['double'],['hold']].forEach(([g2])=>{
        const c=r[g2]||{};
        const cell=document.createElement('div');
        cell.className='gcell'+(c.editable?' edit':'');
        const tt=document.createElement('div'); tt.className='t';
        tt.textContent=c.title||'';
        const ee=document.createElement('div'); ee.className='e';
        ee.textContent=c.effect||'';
        if(!c.title || c.title==='—') cell.classList.add('off');
        cell.title=c.tip||'';
        cell.append(tt,ee);
        // 只有可改的格子才回传；语音键/对焦键这些固定行和 Qt 一样不给点。
        if(c.editable) cell.onclick=()=>postObj({cmd:'keyEdit',vk:r.vk,gesture:g2});
        row.append(cell);
      });
      list.append(row);
    });
  });
  list.scrollTop=keep;
  const hint=$('kmHint'); hint.textContent=k.hint||'';
  hint.style.color=k.hintColor||'';
  const sw=$('kmTakeover');
  sw.classList.toggle('on',!!k.takeover);
  sw.onclick=()=>postObj({cmd:'keyTakeover',on:!k.takeover});
}
let AP_EDIT={source:'startmenu',sources:{},filter:'',loading:false,saving:false,picked:'',confirm:null};
let apNoticeTimer=null;
function apNotice(text,bad){
  const el=$('apNotice'); if(!el) return;
  el.textContent=text||''; el.classList.toggle('bad',!!bad); el.hidden=!text;
  if(apNoticeTimer){clearTimeout(apNoticeTimer);apNoticeTimer=null;}
  if(text) apNoticeTimer=setTimeout(()=>{el.hidden=true;},3200);
}
function apSetNote(text,bad){
  const el=$('apNote'); if(!el) return;
  el.textContent=text||''; el.classList.toggle('bad',!!bad); el.hidden=!text;
}
function apSetCNote(text,bad){
  const el=$('apCNote'); if(!el) return;
  el.textContent=text||''; el.classList.toggle('bad',!!bad); el.hidden=!text;
}
function apSetFieldError(id,msg){
  const el=$(id); if(!el) return;
  el.textContent=msg||''; el.hidden=!msg;
}
function apClearErrors(){
  apSetFieldError('apNameErr','');
  apSetFieldError('apPathErr','');
  apSetNote('',false);
}
function apValidate(){
  const name=(($('apName')&&$('apName').value)||'').trim();
  const path=(($('apPath')&&$('apPath').value)||'').trim();
  const ready=!!(name&&path)&&!AP_EDIT.saving;
  const save=$('apSave'); if(save) save.disabled=!ready;
  return ready;
}
function apSourceFolder(it){
  if(it&&it.folder) return it.folder;
  return AP_EDIT.source==='desktop'?'桌面':'开始菜单';
}
function apSetCounts(){
  const cs=$('apCountStart'); const cd=$('apCountDesk');
  const s=AP_EDIT.sources['startmenu']; const d=AP_EDIT.sources['desktop'];
  if(cs) cs.textContent=s?String((s.items||[]).length):'';
  if(cd) cd.textContent=d?String((d.items||[]).length):'';
}
function apUpdateFade(){
  const wrap=$('apSrcWrap'); const list=$('apSrcList'); if(!wrap||!list) return;
  const scrollable=list.scrollHeight>list.clientHeight+1;
  wrap.classList.toggle('can-scroll',scrollable);
  wrap.classList.toggle('at-end',!scrollable||
    list.scrollTop+list.clientHeight>=list.scrollHeight-2);
}
function apUpdatePicked(){
  const el=$('apPicked'); if(!el) return;
  const path=(($('apPath')&&$('apPath').value)||'').trim();
  if(!path){el.textContent='';el.classList.remove('on');return;}
  const data=AP_EDIT.sources[AP_EDIT.source];
  const hit=((data&&data.items)||[]).find(it=>
    String(it.path||'').toLowerCase()===path.toLowerCase());
  if(hit){
    el.textContent='✓ 已选：'+(hit.name||'')+
      (hit.folder?' · '+apSourceFolder(hit):'');
    el.classList.add('on');
  }else{
    el.textContent='手动填写路径（未从列表选择）';
    el.classList.remove('on');
  }
}
function apUpdateSelection(){
  const curPath=(($('apPath')&&$('apPath').value)||'').trim().toLowerCase();
  document.querySelectorAll('#apSrcList .apsrcitem').forEach(b=>{
    const match=!!curPath&&String(b.dataset.path||'').toLowerCase()===curPath;
    b.classList.toggle('on',match);
  });
}
function apSetSource(src){
  AP_EDIT.source=src;
  document.querySelectorAll('#apForm .aptab').forEach(b=>
    b.classList.toggle('on',b.dataset.src===src));
  const list=$('apSrcList'); if(list) list.scrollTop=0;
  apLoadSource(src);
}
function apLoadSource(src){
  apSetCounts();
  if(AP_EDIT.sources[src]){apRenderSources();return;}
  AP_EDIT.loading=true;
  apRenderSources();
  postObj({cmd:'appSources',source:src});
}
function apPrefetchSource(src){
  if(AP_EDIT.sources[src]) return;
  postObj({cmd:'appSources',source:src});
}
function apRenderSources(){
  const list=$('apSrcList'); if(!list) return;
  const keep=list.scrollTop;
  const clearBtn=$('apFilterClear');
  if(clearBtn) clearBtn.hidden=!(AP_EDIT.filter||'').length;
  apSetCounts();
  list.replaceChildren();
  const data=AP_EDIT.sources[AP_EDIT.source];
  if(!data){
    const d=document.createElement('div');d.className='apsrcempty';
    d.textContent=AP_EDIT.loading?'正在读取…':'请选择来源目录';
    list.append(d);apUpdateFade();apUpdatePicked();return;
  }
  const q=(AP_EDIT.filter||'').trim().toLowerCase();
  const items=(data.items||[]).filter(it=>!q||
    String(it.name||'').toLowerCase().includes(q)||
    String(it.path||'').toLowerCase().includes(q)||
    String(it.folder||'').toLowerCase().includes(q));
  if(!items.length){
    const d=document.createElement('div');d.className='apsrcempty';
    d.textContent=q?'没有匹配的应用':'这个位置没有找到应用或快捷方式';
    list.append(d);apUpdateFade();apUpdatePicked();return;
  }
  const curPath=(($('apPath')&&$('apPath').value)||'').trim().toLowerCase();
  items.forEach(it=>{
    const b=document.createElement('button');
    b.type='button'; b.className='apsrcitem';
    b.dataset.path=it.path||'';
    if(curPath&&String(it.path||'').toLowerCase()===curPath) b.classList.add('on');
    const nm=document.createElement('span');nm.className='nm';
    nm.textContent=it.name||'';
    const tag=document.createElement('span');tag.className='tag';
    tag.textContent=apSourceFolder(it);
    const pt=document.createElement('span');pt.className='pt';
    pt.textContent=it.path||'';
    const sel=document.createElement('span');sel.className='sel';
    sel.textContent='✓ 已选';
    b.title=(it.path||'')+(it.folder?'\n'+it.folder:'');
    b.onclick=()=>{
      $('apName').value=it.name||'';
      $('apPath').value=it.path||'';
      apClearErrors();
      AP_EDIT.saving=false;
      apValidate();
      apUpdateSelection();
      apUpdatePicked();
    };
    b.append(nm,tag,pt,sel);
    list.append(b);
  });
  list.scrollTop=keep;
  apUpdateFade();
  apUpdatePicked();
  setTimeout(apUpdateFade,0);
}
function apOpenForm(){
  const m=$('apMask'); if(!m) return;
  AP_EDIT.source='startmenu'; AP_EDIT.sources={}; AP_EDIT.filter='';
  AP_EDIT.loading=false; AP_EDIT.saving=false; AP_EDIT.confirm=null;
  $('apForm').hidden=false; $('apConfirm').hidden=true;
  $('apSave').hidden=false; $('apConfirmBtn').hidden=true;
  $('apConfirmBtn').disabled=false;
  $('apDTitle').textContent='添加应用';
  $('apName').value=''; $('apPath').value=''; $('apAlias').value='';
  $('apFilter').value='';
  const clearBtn=$('apFilterClear'); if(clearBtn) clearBtn.hidden=true;
  document.querySelectorAll('#apForm .aptab').forEach(b=>
    b.classList.toggle('on',b.dataset.src==='startmenu'));
  apClearErrors();
  apSetCNote('',false);
  apValidate();
  apUpdatePicked();
  m.hidden=false;
  apLoadSource('startmenu');
  apPrefetchSource('desktop');
  setTimeout(()=>{const f=$('apFilter');if(f)f.focus();},0);
}
function apClose(){
  const m=$('apMask'); if(m) m.hidden=true;
  AP_EDIT.confirm=null;
}
function apOpenConfirm(kind,row){
  const m=$('apMask'); if(!m) return;
  AP_EDIT.confirm={kind:kind,row:row||null};
  $('apForm').hidden=true; $('apConfirm').hidden=false;
  $('apSave').hidden=true; $('apConfirmBtn').hidden=false;
  $('apConfirmBtn').disabled=false;
  let title='',text='',label='确认';
  if(kind==='remove'){
    title='移除自定义应用';
    text='不再通过语音/按键打开「'+(row.name||'')+'」？应用本身不会被卸载。';
    label='确认移除';
  }else if(kind==='hide'){
    title='隐藏内置应用';
    text='从应用页隐藏「'+(row.name||'')+'」？应用本身不会被卸载，随时可点「恢复默认」找回。';
    label='确认隐藏';
  }else{
    title='恢复默认';
)HTML") + QString::fromUtf8(R"HTML(    const hidden=(APPS&&APPS.hiddenApps)||[];
    text='把所有被隐藏的内置应用重新显示到应用页'+
      (hidden.length?'（'+hidden.map(x=>x.name||x.id).join('、')+'）':'')+'？';
)HTML") + QString::fromUtf8(R"HTML(    label='恢复默认';
  }
  $('apDTitle').textContent=title;
  $('apCText').textContent=text;
  $('apConfirmBtn').textContent=label;
  apSetCNote('',false);
  m.hidden=false;
}
function apSaveForm(){
  const name=($('apName').value||'').trim();
  const path=($('apPath').value||'').trim();
  apClearErrors();
  if(!name) apSetFieldError('apNameErr','请填写名称');
  if(!path) apSetFieldError('apPathErr','请填写路径');
  if(!name||!path) return;
  if(AP_EDIT.saving) return;
  AP_EDIT.saving=true;
  apValidate();
  const aliases=($('apAlias').value||'').split(/[\s,，]+/).map(s=>s.trim()).filter(Boolean);
  apSetNote('正在保存…',false);
  postObj({cmd:'appAdd',name:name,path:path,aliases:aliases});
}
function apConfirmSubmit(){
  const c=AP_EDIT.confirm; if(!c) return;
  $('apConfirmBtn').disabled=true;
  apSetCNote('',false);
  if(c.kind==='remove') postObj({cmd:'appRemove',name:c.row.name,path:c.row.customPath});
)HTML") + QString::fromUtf8(R"HTML(  else if(c.kind==='hide') postObj({cmd:'appHide',id:c.row.id});
  else postObj({cmd:'appRestore'});
}
function apOnResult(res){
  if(!res||typeof res!=='object') return;
  const cmd=res.cmd||'';
  // 派发页移除/恢复 Agent：目录已由服务端推新（__setSessions），这里只报提示。
  if(cmd==='agentHide'||cmd==='agentRestore'){
    if(res.ok){
      showDspNotice(cmd==='agentHide'
        ?('已移除「'+(res.name||'')+'」，可点「恢复已移除」找回')
        :'已恢复移除的 Agent');
    }else showDspNotice(res.error||'操作失败',true);
    return;
  }
  if(cmd==='appSources'){
    if(res.source){
      if(AP_EDIT.source===res.source) AP_EDIT.loading=false;
      AP_EDIT.sources[res.source]=res;
    }
    apSetCounts();
    if(!$('apMask').hidden && !$('apForm').hidden && AP_EDIT.source===res.source)
      apRenderSources();
    return;
  }
  if(cmd==='appPickFile'){
    if(res.ok&&res.path){
      $('apPath').value=res.path;
      if(res.name&&!($('apName').value||'').trim()) $('apName').value=res.name;
      apClearErrors();
      AP_EDIT.saving=false;
      apValidate();
      apUpdateSelection();
      apUpdatePicked();
    }
    return;
  }
  if(!res.ok){
    const msg=res.error||'操作失败';
    if(cmd==='appAdd'){
      AP_EDIT.saving=false;
      apValidate();
      if(msg.includes('名字')) apSetFieldError('apNameErr',msg);
      else if(msg.includes('名称')&&msg.includes('路径')){
        if(!($('apName').value||'').trim()) apSetFieldError('apNameErr','必填');
        if(!($('apPath').value||'').trim()) apSetFieldError('apPathErr','必填');
      }else apSetNote(msg,true);
    }else if(cmd==='appRemove'||cmd==='appHide'||cmd==='appRestore'){
      $('apConfirmBtn').disabled=false;apSetCNote(msg,true);
    }else apNotice(msg,true);
    return;
  }
  if(cmd==='appAdd'){
    AP_EDIT.saving=false;
    apValidate();
    apClose();
    apNotice('已添加「'+(res.name||'')+'」',false);
  }else if(cmd==='appRemove'){
    $('apConfirmBtn').disabled=false;apClose();
    apNotice('已移除自定义应用'+(res.name?'「'+res.name+'」':''),false);
  }else if(cmd==='appHide'){
    $('apConfirmBtn').disabled=false;apClose();
    apNotice('已隐藏'+(res.name?'「'+res.name+'」':'')+'，可点「恢复默认」找回',false);
  }else if(cmd==='appRestore'){
    $('apConfirmBtn').disabled=false;apClose();
    apNotice('已恢复默认',false);
  }else if(cmd==='appRescan'){
    AP_EDIT.sources={};
    apSetCounts();
    apNotice('已重新扫描',false);
  }
}
window.__setAppResult=apOnResult;
function apAppsColumns(cw,n){
  const gap=8,minW=84,maxW=112,maxCols=12;
  const count=Math.max(1,n||0);
  let best=0,bestScore=Infinity;
  for(let c=1;c<=maxCols&&c<=count;c++){
    const w=(cw-(c-1)*gap)/c;
    if(w<=0)continue;
    if(c>1&&w<minW)continue;
    if(w>maxW&&c<maxCols)continue;
    const rows=Math.ceil(count/c);
    const leftover=rows*c-count;
    const score=leftover*1000+Math.abs(w-100);
    if(score<bestScore){bestScore=score;best=c;}
  }
  if(!best)best=Math.max(2,Math.min(6,Math.floor((cw+gap)/(96+gap))));
  return Math.max(2,Math.min(best,maxCols));
}
function apRenderEditButton(){
  const b=$('apEdit'); if(!b)return;
  b.innerHTML=APPS_EDITING?AP_ICON_DONE:AP_ICON_EDIT;
  b.classList.toggle('on',APPS_EDITING);
  b.setAttribute('aria-pressed',APPS_EDITING?'true':'false');
  b.setAttribute('aria-label',APPS_EDITING?'完成编辑':'编辑应用');
  b.title=APPS_EDITING?'完成编辑，恢复点卡启动':
    '编辑应用：进入后可移除自定义应用或隐藏内置应用';
}
function apToggleEdit(){
  APPS_EDITING=!APPS_EDITING;
  apRenderEditButton();
  renderApps();
}
function renderApps(){
  const a=APPS||{};
  const list=$('apList'); const keep=list.scrollTop; list.replaceChildren();
  const rows=a.rows||[];
  apRenderEditButton();
  // 列数按容器宽度和条目数选：卡片保持紧凑宽度，最后一行尽量不空太多。
  const cw=list.clientWidth||list.parentElement.clientWidth||640;
  list.style.columnCount=String(apAppsColumns(cw,rows.length));
  const hidden=a.hiddenApps||[];
  const rb=$('apRestore');
  if(rb){
    rb.hidden=!hidden.length;
    rb.title=hidden.length?'恢复被隐藏的内置应用：'+
      hidden.map(x=>x.name||x.id).join('、'):'恢复被隐藏的内置应用';
  }
  rows.forEach(r=>{
    const card=document.createElement('div');
    card.className='appcard'+(r.found?' on':'')+(APPS_EDITING?' editing':'');
    const ico=document.createElement('div'); ico.className='aico';
    if(r.icon){
      const im=document.createElement('img'); im.src=r.icon; im.alt='';
      ico.append(im);
    }
    const n=document.createElement('span'); n.className='aname';
    n.textContent=r.name||'';
    card.append(ico,n);
    const stateText=String(r.state||'');
    if(stateText){
      const s=document.createElement('span');
      const accent=(stateText==='自定义'||stateText==='网址');
      s.className='astate'+(r.found?'':' miss')+(accent?' accent':'');
      s.textContent=stateText; s.title=r.stateTip||'';
      card.append(s);
    }
    if(APPS_EDITING){
      const del=document.createElement('button'); del.className='adel';
      del.type='button'; del.textContent='×';
      if(r.custom){
        del.title='从自定义应用里移除（不影响应用本身）';
        del.onclick=(e)=>{e.stopPropagation();apOpenConfirm('remove',r);};
      }else{
        del.title='从应用页隐藏（可在「恢复默认」找回）';
        del.onclick=(e)=>{e.stopPropagation();apOpenConfirm('hide',r);};
      }
      card.append(del);
    }
    if(r.found && !APPS_EDITING){
      card.title='现在打开一次（语音说「打开 '+(r.name||'')+'」同样有效）';
      card.onclick=()=>postObj({cmd:'appOpen',id:r.id});
    }else if(APPS_EDITING){
      card.title='编辑模式：点右上角 × '+(r.custom?'移除自定义应用':'隐藏内置应用');
    }else{
      card.title=r.stateTip||'没装';
    }
    list.append(card);
  });
  list.scrollTop=keep;
  const sum=$('apSummary');
  sum.textContent=a.summary||'';
  sum.title=a.summaryTip||'';
  const v=$('apVoice');
  v.classList.toggle('on',!!a.voiceLaunch);
  v.onclick=()=>postObj({cmd:'appVoice',on:!a.voiceLaunch});
  const sy=$('apSystem');
  sy.classList.toggle('on',!!a.systemControl);
  sy.onclick=()=>postObj({cmd:'appSystem',on:!a.systemControl});
}
function renderGuide(){
  const g=GUIDE||{};
  const body=$('guBody'); const keep=body.scrollTop; body.replaceChildren();
  const intro=document.createElement('div'); intro.className='mutedline';
  intro.style.marginBottom='14px'; intro.textContent=g.intro||'';
  body.append(intro);
  (g.sections||[]).forEach(sec=>{
    const box=document.createElement('div'); box.className='gsec';
    const h=document.createElement('div'); h.className='ghead';
    h.textContent=sec.title||''; box.append(h);
    (sec.rows||[]).forEach(pair=>{
      const r=document.createElement('div'); r.className='grow';
      const kk=document.createElement('div'); kk.className='gk';
      kk.textContent=pair[0]||'';
      const vv=document.createElement('div'); vv.className='gt';
      vv.textContent=pair[1]||'';
      r.append(kk,vv); box.append(r);
    });
    body.append(box);
  });
  const links=document.createElement('div'); links.className='links';
  const mk=(label,fn)=>{const b=document.createElement('button');
    b.className='btn'; b.textContent=label; b.onclick=fn; return b;};
  links.append(mk('官网  ↗',()=>postObj({cmd:'guideSite'})));
  links.append(mk('GitHub  ↗',()=>postObj({cmd:'guideGithub'})));
  const copy=mk('复制安装话术',()=>{
    postObj({cmd:'guideCopy'});
    copy.textContent='已复制 ✓ 去粘给 Agent';
    setTimeout(()=>{copy.textContent='复制安装话术';},2600);
  });
  links.append(copy);
  const v=document.createElement('span'); v.className='mutedline';
  v.style.marginLeft='8px'; v.textContent='当前版本 v'+(g.version||'');
  links.append(v);
  body.append(links);
  body.scrollTop=keep;
}
// ---------- 派发页：Agent / 项目 / 会话 → 聊天记录 → 派发 ----------
function dspAgo(iso){
  const t=Date.parse(iso||'');if(isNaN(t))return '';
  const s=Math.max(0,(Date.now()-t)/1000);
  if(s<60)return '刚刚';
  if(s<3600)return Math.floor(s/60)+' 分钟前';
  if(s<86400)return Math.floor(s/3600)+' 小时前';
  if(s<86400*30)return Math.floor(s/86400)+' 天前';
  return new Date(t).toLocaleDateString();
}
function dspHasProject(p){
  const b=base(p);return !!b&&b!=='.'&&b!=='..';
}
function dspProjectName(p){return dspHasProject(p)?base(p):'未分类任务';}
// 分组必须按完整路径，不能只按最后一级目录：同名 tuwen-editor 可能同时存在
// 活跃仓库和桌面旧目录，按 basename 合并会把活跃项目误标成已归档。
function projectKey(p){
  return String(p||'').trim().replace(/[\\/]+$/,'').replace(/\//g,'\\').toLowerCase();
}
function projectParentName(p){
  const t=String(p||'').trim().replace(/[\\/]+$/,'');
  const i=Math.max(t.lastIndexOf('/'),t.lastIndexOf('\\'));
  return i<0?'':base(t.slice(0,i));
}
function requestSessions(force){
  if(DSP_LOADING)return;
  if(!force&&DSP&&Date.now()-DSP_AT<30000)return;
  DSP_LOADING=true;
  const btn=$('dspRefresh');if(btn)btn.disabled=true;
  postObj({cmd:'sessionsLoad'});
  if(DSP_TIMER)clearTimeout(DSP_TIMER);
  DSP_TIMER=setTimeout(()=>{
    if(!DSP_LOADING)return;
    DSP_LOADING=false;
    const b=$('dspRefresh');if(b)b.disabled=false;
    if(activeTab==='dispatch'&&!dchatOpen)render();
  },12000);
}
window.__setSessions=function(c){
  const wasEmpty=!DSP;
  DSP=c||{};DSP_LOADING=false;DSP_AT=Date.now();
  if(wasEmpty)DSP_NEW=true;
  if(DSP_TIMER){clearTimeout(DSP_TIMER);DSP_TIMER=null;}
  const btn=$('dspRefresh');if(btn)btn.disabled=false;
  const agents=DSP.agents||[];
  if(!agents.some(a=>a.exe===DSP_SELECTED))DSP_SELECTED=agents.length?agents[0].exe:'';
  DSP_SIG='';
  if(activeTab==='dispatch'&&!dchatOpen)render();
};
function dspAgentChip(agent){
  const b=document.createElement('button');b.className='dspagent';
  b.classList.toggle('on',agent.exe===DSP_SELECTED);
  b.setAttribute('aria-pressed',String(agent.exe===DSP_SELECTED));
  const st=document.createElement('span');st.className='st'+(agent.alive?' on':'');
  const name=document.createElement('span');name.textContent=agent.name||agent.exe;
  const n=document.createElement('span');n.className='n';
  n.textContent=String((agent.sessions||[]).length);
  b.append(st,name,n);
  b.title='点按切换；右键可把这个 Agent 从派发页移除（会话记录保留，可恢复）';
  // 右键移除：已卸载的宿主会话记录还在，目录会一直列着——手动清掉展示，
  // 不删记录，「恢复已移除」找回（与手机长按同一 agentHide 通道）。
  b.oncontextmenu=(e)=>{
    e.preventDefault();
    if(!confirm('从派发页移除「'+(agent.name||agent.exe)+'」？常用于已卸载的 Agent；会话记录不会被删除，可点「恢复已移除」找回。'))return;
    postObj({cmd:'agentHide',exe:agent.exe});
  };
  b.onclick=()=>{
    if(DSP_SELECTED===agent.exe)return;
    DSP_SELECTED=agent.exe;DSP_SIG='';
    if(DSP_CLEAN)DSP_DEL_SEL.clear();
    $('dspList').scrollTop=0;render();
  };
  return b;
}
// 「恢复已移除」入口：有移除项才出现；全部 Agent 都被移除时也要能找回。
function dspRestoreChip(){
  const hidden=(DSP&&DSP.hidden_agents)||[];
  if(!hidden.length)return null;
  const b=document.createElement('button');b.className='dspagent';
  b.style.opacity='.7';
  b.textContent='恢复已移除 · '+hidden.length;
  b.title='已移除：'+hidden.map(a=>a.name||a.exe).join('、');
  b.onclick=()=>{
    if(!confirm('把已移除的 Agent 重新显示到派发页（'+hidden.map(a=>a.name||a.exe).join('、')+'）？'))return;
    postObj({cmd:'agentRestore'});
  };
  return b;
}
function dspSession(agent,row,archived){
  const el=document.createElement('div');el.className='dspsess';
  if(row.can_dispatch===false)el.classList.add('readonly');
  if(DSP_CLEAN)el.classList.add('clean');
  const key=agent.exe+'|'+row.id;
  if(DSP_CLEAN&&DSP_DEL_SEL.has(key))el.classList.add('sel');
  el.tabIndex=0;el.setAttribute('role','button');
  el.setAttribute('aria-label',(row.title||'会话')+'，'+
    (dspHasProject(row.project)&&!row.generated?dspProjectName(row.project):'未分类任务')+
    '，'+dspAgo(row.updated_at));
  let chk=null;
  if(DSP_CLEAN){
    if(row.can_delete===false){
      const ro=document.createElement('span');ro.className='ro';ro.textContent='不可删';
      el.append(ro);
    }else{
      chk=document.createElement('span');
      chk.className='dspcheck'+(DSP_DEL_SEL.has(key)?' on':'');
      chk.setAttribute('aria-hidden','true');
      el.append(chk);
    }
  }
  const t=document.createElement('div');t.className='t';
  const title=document.createElement('div');title.className='title';
  title.textContent=row.title
   // 没标题的会话别显示编号（没信息量）：用最近一条消息摘要（去「来源：」前缀）
   ||String(row.message||'').replace(/^[^：]{1,24}：/,'').trim().slice(0,26)
   ||('会话 '+String(row.id||'').slice(0,8));
  const sub=document.createElement('div');sub.className='sub';
  const upd=document.createElement('span');upd.className='u';
  upd.textContent='最近更新 · '+dspAgo(row.updated_at);
  sub.append(upd);
  if(row.can_dispatch===false){
    const ro=document.createElement('span');ro.className='ro';ro.textContent='只读';
    sub.append(ro);
  }
  t.append(title,sub);
  el.append(t);
  if(row.stage){
    const st=document.createElement('span');st.className='st';
)HTML") + QString::fromUtf8(R"HTML(    st.style.color=COLOR[row.stage]||'var(--muted)';
    st.textContent=LABEL[row.stage]||'';
    el.append(st);
  }
  if(!DSP_CLEAN&&row.can_delete!==false){
    const del=document.createElement('button');del.className='dspdel';
)HTML") + QString::fromUtf8(R"HTML(    del.innerHTML=DEL_ICON;
    del.setAttribute('aria-label','删除会话');
    del.disabled=DSP_DELETING;
    del.title=row.delete_mode==='host'
      ?'按 OpenSquilla 官方接口删除：宿主侧真删、不进回收站、不可恢复'
      :'把这条会话移入回收站，可随时恢复；一分钟内有写入的会话会被拒';
    del.onclick=e=>{e.stopPropagation();deleteRows([{agent,row}]);};
    el.append(del);
  }else if(!DSP_CLEAN){
    const arr=document.createElement('span');arr.className='arr';arr.textContent='›';
    el.append(arr);
  }
  const toggle=()=>{
    if(DSP_DELETING||row.can_delete===false)return;
    if(DSP_DEL_SEL.has(key))DSP_DEL_SEL.delete(key);else DSP_DEL_SEL.add(key);
    el.classList.toggle('sel',DSP_DEL_SEL.has(key));
    if(chk)chk.classList.toggle('on',DSP_DEL_SEL.has(key));
    updateDspBatch();
  };
  const open=()=>{if(DSP_CLEAN)toggle();else openDSession(agent,row);};
  el.onclick=open;
)HTML") + QString::fromUtf8(R"HTML(  el.onkeydown=e=>{if(e.key==='Enter'||e.key===' '){e.preventDefault();open();}};
  return el;
}
// stateKeyOverride：同名的两个组（活跃的「未分类任务」和它的已归档组）不能
// 共用折叠状态，各给一个 key。hideBadge：归档分区里的组头不再重复「已归档」。
function dspGroup(agent,label,rows,fullProject,archived,defaultOpen,stateKeyOverride,hideBadge){
  const groupKey=fullProject?projectKey(fullProject):'__ungrouped';
  const stateKey=stateKeyOverride||(agent.exe+'|'+groupKey);
  const group=document.createElement('div');group.className='dspgroup';
  if(archived)group.classList.add('archived');
  const head=document.createElement('button');head.className='dspghead';
  const chev=document.createElement('span');chev.className='dspgchev';chev.textContent='›';
  const name=document.createElement('span');name.className='dspgname';name.textContent=label;
  head.append(chev,name);
  if(archived&&!hideBadge){
    const a=document.createElement('span');a.className='dspgarch';a.textContent='已归档';
    head.append(a);
  }
  const count=document.createElement('span');count.className='dspgcount';
  count.textContent=rows.length+' 个';
  head.append(count);
  head.title=fullProject||'没有项目的单任务会话（含宿主自动生成的临时工作区）';
  const body=document.createElement('div');body.className='dspbody';
  rows.forEach(row=>body.append(dspSession(agent,row,archived)));
  const stored=DSP_GROUP_STATE.get(stateKey);
  const open=(DSP_CLEAN&&archived)?true
    :(stored===undefined?!!defaultOpen:stored);
  group.classList.toggle('closed',!open);
  body.hidden=!open;
  head.setAttribute('aria-expanded',String(open));
  head.onclick=()=>{
    const opening=body.hidden;
    body.hidden=!opening;
    group.classList.toggle('closed',!opening);
    head.setAttribute('aria-expanded',String(opening));
    DSP_GROUP_STATE.set(stateKey,opening);
  };
  group.append(head,body);
  return group;
}
// 已归档单独成区：整区默认收起（用户 2026-11-17 定：别跟活跃项目混在一串），
// 展开后内部仍按项目分组——结构跟活跃区一样，只是归属和视觉层级低一档。
// 清理入口就放在区头右侧（用户 2026-11-17 定）：清理的对象就是这一区。
function dspArchiveSection(agent,count,defaultOpen,deletable,cleaning){
  const sec=document.createElement('div');sec.className='dspsec';
  const head=document.createElement('div');head.className='dspsechead';
  const fold=document.createElement('button');fold.className='dspsecfold';
  const chev=document.createElement('span');chev.className='dspsecchev';chev.textContent='›';
  const name=document.createElement('span');name.className='dspsecname';name.textContent='已归档';
  const cnt=document.createElement('span');cnt.className='dspseccount';
  cnt.textContent=count+' 个会话';
  fold.append(chev,name,cnt);
  fold.title='已归档会话：项目目录已不存在，或宿主侧已归档。展开可查看记录、删除（进回收站）。';
  head.append(fold);
  // 批量开关已升到页头（2026-11-20 对 Magpie 放开任意会话可删后，
  // 批量不再只针对这一区）。
  const body=document.createElement('div');body.className='dspsecbody';
  const stateKey=agent.exe+'|__archive-section';
  const stored=DSP_GROUP_STATE.get(stateKey);
  // 清理模式必须展开（要挑条目），不管之前手动收成什么样。
  const open=cleaning?true:(stored===undefined?!!defaultOpen:stored);
  const labelOf=opening=>'已归档，'+count+' 个会话，'+(opening?'已展开':'已收起');
  sec.classList.toggle('closed',!open);
  body.hidden=!open;
  fold.setAttribute('aria-expanded',String(open));
  fold.setAttribute('aria-label',labelOf(open));
  fold.onclick=()=>{
    const opening=body.hidden;
    body.hidden=!opening;
    sec.classList.toggle('closed',!opening);
    fold.setAttribute('aria-expanded',String(opening));
    fold.setAttribute('aria-label',labelOf(opening));
    DSP_GROUP_STATE.set(stateKey,opening);
  };
  sec.append(head,body);
  return {el:sec,body};
}
function dspDeletableRows(agent){
  // 任意会话可删（对 Magpie：门槛是宿主支持 + 60s 活跃窗口，不是归档）。
  return (agent&&agent.sessions||[]).filter(r=>r.can_delete!==false);
}
function dspCurrentAgent(){
  const agents=DSP&&DSP.agents||[];
  return agents.find(a=>a.exe===DSP_SELECTED)||agents[0]||null;
}
function updateDspBatch(){
  const agent=dspCurrentAgent();
  const rows=dspDeletableRows(agent);
  const tt=$('dspBatchToggle');
  if(tt){
    tt.hidden=!(rows.length||DSP_CLEAN);
    tt.textContent=DSP_CLEAN?'退出批量':'批量删除';
    tt.classList.toggle('on',DSP_CLEAN);
    tt.disabled=DSP_DELETING;
  }
  $('dspBatch').hidden=!DSP_CLEAN;
  $('dspBatchCount').textContent='已选 '+DSP_DEL_SEL.size+' 条';
  $('dspRefresh').disabled=DSP_DELETING;
  $('dspDelete').disabled=DSP_DELETING||!DSP_DEL_SEL.size;
  $('dspDelete').textContent=DSP_DELETING?'移入回收站中…':'移入回收站';
  $('dspCheckAll').disabled=DSP_DELETING||!rows.length;
  $('dspCheckAll').textContent=(rows.length&&DSP_DEL_SEL.size===rows.length)?'全不选':'全选';
  updateDspTrashBtn();
}
function showDspNotice(text,bad){
  const el=$('dspNotice');if(!el)return;
  el.hidden=false;el.textContent=text;el.classList.toggle('bad',!!bad);
  if(DSP_NOTICE_TIMER)clearTimeout(DSP_NOTICE_TIMER);
  DSP_NOTICE_TIMER=setTimeout(()=>{el.hidden=true;el.textContent='';},6500);
}
function deleteRows(pairs){
  if(DSP_DELETING||!pairs.length)return;
  DSP_DELETING=true;
  updateDspBatch();
  const items=pairs.map(({agent,row})=>({exe:agent.exe,session:row.id,
    project:row.project||'',title:row.title||''}));
  showDspNotice('等待确认：将删除 '+items.length+' 条会话…');
  postObj({cmd:'sessionDelete',items});
}
window.__setDeleteResult=function(r){
  DSP_DELETING=false;updateDspBatch();
  if(!r)return;
  if(r.canceled){showDspNotice('已取消，没有删除任何会话。');return;}
  if(r.host){ // OpenSquilla 真删终态（单条）：只报结果，不动批量态。
    if(r.ok)showDspNotice('OpenSquilla 已删除该会话（宿主真删，不进回收站）。');
    else showDspNotice('OpenSquilla 删除失败：'+(r.error||'未知原因'),true);
    return;
  }
  const failed=(r.failed||[]).length;
  if((r.deleted||0)>0||r.host_pending){
    DSP_CLEAN=false;DSP_DEL_SEL.clear();DSP_SIG='';
    showDspNotice('已移入回收站 '+(r.deleted||0)+' 条会话'
      +(r.host_pending?('，另有 '+r.host_pending+' 条走 OpenSquilla 官方接口删除（真删，等回执）'):'')
      +(failed?'，'+failed+' 条失败':''),failed>0);
    render();
    requestSessions(true);
  }else{
    showDspNotice('没有删除成功：'+((r.error||'未知原因')),true);
  }
};
function updateDspTrashBtn(){
  const b=$('dspTrash');if(!b)return;
  const n=DSP_TRASH?DSP_TRASH.length:0;
  // 常驻可见：只按「条目>0」显示的话，从没开过回收站的人永远找不到入口
  // （里面可能正躺着恢复无门的会话）。
  b.hidden=false;
  b.textContent='回收站'+(n?(' '+n):'');
  b.classList.toggle('on',DSP_TRASH_OPEN);
}
function openTrash(){
  if(DSP_TRASH_BUSY)return;
  DSP_TRASH_OPEN=!DSP_TRASH_OPEN;DSP_TRASH_ASK='';
  if(DSP_TRASH_OPEN){DSP_CLEAN=false;DSP_DEL_SEL.clear();}  // 两面互斥
  $('dspNotice').hidden=true;
  if(DSP_TRASH_OPEN&&!DSP_TRASH){DSP_TRASH_BUSY=true;postObj({cmd:'trashList'});}
  DSP_SIG='';render();
}
window.__setTrash=function(j){
  DSP_TRASH_BUSY=false;
  if(!j)return;
  DSP_TRASH=j.items||[];
  if(j.notice)showDspNotice(j.notice,!!j.bad);
  DSP_SIG='';render();
}
function trashAsk(which,label,cmd){
  if(DSP_TRASH_BUSY)return;
  if(DSP_TRASH_ASK!==which){
    DSP_TRASH_ASK=which;render();
    setTimeout(()=>{if(DSP_TRASH_ASK===which){DSP_TRASH_ASK='';render();}},4000);
    return;
  }
  DSP_TRASH_ASK='';DSP_TRASH_BUSY=true;void label;
  postObj(Object.assign({cmd},which==='__all__'?{}:{key:which}));render();
}
function renderTrash(){
  const list=$('dspList');list.hidden=false;$('dspEmpty').hidden=true;
  $('dspBatch').hidden=true;
  list.replaceChildren();
  const head=document.createElement('div');head.className='dsptrashhead';
  const t=document.createElement('span');t.className='dsptrashtitle';
  t.textContent='回收站 · '+(DSP_TRASH?DSP_TRASH.length+' 条':'读取中…');
  const sp=document.createElement('span');sp.className='spacer';
  const ask=document.createElement('button');ask.className='btn';
  ask.textContent=DSP_TRASH_ASK==='__all__'?'再点一次确认清空':'彻底清空';
  ask.disabled=DSP_TRASH_BUSY||!(DSP_TRASH&&DSP_TRASH.length);
  ask.title='删除所有回收条目（不可恢复）；活跃会话的自动删除从不进这一步';
  ask.onclick=()=>trashAsk('__all__','','trashPurgeAll');
  const close=document.createElement('button');close.className='ghost';
  close.textContent='关闭';close.onclick=openTrash;
  head.append(t,sp,ask,close);
  const note=document.createElement('div');note.className='dsptrashnote';
  note.textContent='删除 = 移入回收站，随时可恢复；只有这里的「彻底删除」才真删，应用永不自动清空。';
  list.append(head,note);
  (DSP_TRASH||[]).forEach(r=>{
    const row=document.createElement('div');row.className='dsptrashrow';
    const main=document.createElement('div');main.className='dsptrashmain';
    const ttl=document.createElement('div');ttl.className='dsptrashttl';
    ttl.textContent=r.title||r.session||r.key;
    const meta=document.createElement('div');meta.className='dsptrashmeta';
    const kb=Math.round((r.size||0)/1024);
    meta.textContent=[r.exe,(r.deleted||'').replace('T',' ').slice(0,16),
      (kb>=1024?(kb/1024).toFixed(1)+' MB':kb+' KB')].filter(Boolean).join(' · ')
      +(r.damaged?' · 清单损坏（不能恢复）':'');
    main.append(ttl,meta);
    const ops=document.createElement('div');ops.className='dsptrashops';
    const rst=document.createElement('button');rst.className='ghost';
    rst.textContent='恢复';rst.disabled=DSP_TRASH_BUSY||!!r.damaged;
    rst.title='把会话文件放回宿主原位；原位已有同名文件时整体拒绝';
    // 恢复不毁数据，一步直发；两步确认只留给「彻底删除」。
    rst.onclick=()=>{ if(DSP_TRASH_BUSY)return;
      DSP_TRASH_BUSY=true;postObj({cmd:'trashRestore',key:r.key});render(); };
    const del=document.createElement('button');del.className='ghost';
    del.textContent=DSP_TRASH_ASK===r.key?'确认删除':'彻底删除';
    del.disabled=DSP_TRASH_BUSY;
    del.onclick=()=>trashAsk(r.key,'','trashPurge');
    ops.append(rst,del);
    row.append(main,ops);
    list.append(row);
  });
  if(DSP_TRASH&&!DSP_TRASH.length){
    const e=document.createElement('div');e.className='dspempty';
    e.textContent='回收站是空的。在「已归档」区点「清理归档」删除的会话会先进到这里。';
    list.append(e);
  }
  updateDspTrashBtn();
}
function renderDispatch(){
  const list=$('dspList'),chips=$('dspAgents');
  if(DSP_TRASH_OPEN){renderTrash();return;}
  if(!DSP){
    chips.replaceChildren();
    $('dspEmpty').hidden=true;list.hidden=false;
    list.replaceChildren();
    const d=document.createElement('div');d.className='dspempty';
    d.textContent=DSP_LOADING?'正在读取会话目录…':'会话目录还没加载';
    list.append(d);
    $('dspSummary').textContent=DSP_LOADING?'读取中…':'';
    if(!DSP_LOADING)requestSessions();
    return;
  }
  const agents=DSP.agents||[];
  if(!agents.length){
    chips.replaceChildren();list.replaceChildren();list.hidden=true;
    const rc=dspRestoreChip();if(rc)chips.append(rc);
    $('dspEmpty').hidden=false;$('dspSummary').textContent='';
    $('dspBatch').hidden=true;
    return;
  }
  if(!agents.some(a=>a.exe===DSP_SELECTED))DSP_SELECTED=agents[0].exe;
  const sig=DSP_SELECTED+'|'+(DSP_CLEAN?'clean':'')+'|'+JSON.stringify(DSP);
  if(sig===DSP_SIG){updateDspBatch();return;}
  DSP_SIG=sig;
  chips.replaceChildren();
  agents.forEach(a=>chips.append(dspAgentChip(a)));
  const rc=dspRestoreChip();if(rc)chips.append(rc);
  const agent=agents.find(a=>a.exe===DSP_SELECTED)||agents[0];
  const rows=agent.sessions||[];
  const groups=new Map(),unclassified=[];
  rows.forEach(row=>{
    // 没有项目，或项目是宿主自动生成的临时工作区（WorkBuddy 的日期目录等）：
    // 都是「单任务」，统一进未分类任务，不按目录名/日期各开一组。
    if(!dspHasProject(row.project)||row.generated){unclassified.push(row);return;}
    const key=projectKey(row.project);
    if(!groups.has(key))groups.set(key,{path:row.project,items:[]});
    groups.get(key).items.push(row);
  });
  const allGroups=[...groups.values()];
  const nameHits=new Map();
  allGroups.forEach(g=>{
    const n=base(g.path).toLowerCase();
    nameHits.set(n,(nameHits.get(n)||0)+1);
  });
  const active=[],archived=[];
  allGroups.forEach(g=>{
    let label=base(g.path);
    if(nameHits.get(label.toLowerCase())>1){
      const parent=projectParentName(g.path);
      if(parent)label+=' · '+parent;
    }
    // 同一项目按每行自己的归档状态拆两组：活跃组只放未归档的会话，已归档的
    // （老路径、宿主归档）单独进「已归档」区，两边绝不混在一组里。
    const key=projectKey(g.path);
    const live=g.items.filter(r=>!r.archived);
    const dead=g.items.filter(r=>!!r.archived);
    if(live.length)active.push({key,label,items:live,fullProject:g.path});
    if(dead.length)archived.push({key,label,items:dead,fullProject:g.path});
  });
)HTML") + QString::fromUtf8(R"HTML(  // 未分类任务同样按归档拆：活跃单任务留在上面，已归档单任务进已归档区。
  const uncLive=unclassified.filter(r=>!r.archived);
  const uncDead=unclassified.filter(r=>!!r.archived);
  const deletable=dspDeletableRows(agent);
)HTML") + QString::fromUtf8(R"HTML(  // 选择里已经不在当前可删集（别的 Agent/已删）的项清掉。
  if(DSP_CLEAN){
    const valid=new Set(deletable.map(r=>agent.exe+'|'+r.id));
    DSP_DEL_SEL.forEach(k=>{if(!valid.has(k))DSP_DEL_SEL.delete(k);});
  }
  $('dspRefresh').hidden=DSP_CLEAN;
  $('dspBatch').hidden=!DSP_CLEAN;
  // 摘要只报活跃面：归档数量交给底部「已归档」区头，主线不混着算。
  // 未分类任务的条数不进摘要（用户 2026-11-19）：上面对齐数字后它只会
  // 把行挤成两行，组头本来也带数量，摘要里重复。
  const liveCount=rows.filter(r=>!r.archived).length;
  $('dspSummary').textContent=DSP_CLEAN
    ?(agent.name+' · 选择要删除的会话 · '+deletable.length+' 条可删')
    :(agent.name+' · '+active.length+' 个项目'
      +' · '+liveCount+' 个活跃会话');
  const keep=list.scrollTop;list.replaceChildren();list.hidden=false;
  $('dspEmpty').hidden=true;
)HTML") + QString::fromUtf8(R"HTML(  // 批量模式不再只筛归档：任意会话可删（对 Magpie），不可删的行自带「不可删」标。
  const shown=archived;
  const uncShown=uncDead;
  if(!rows.length){
    list.hidden=true;$('dspEmpty').hidden=false;
    $('dspEmpty').querySelector('b').textContent='还没有可读的会话';
  }else{
    active.forEach((g,i)=>list.append(
      dspGroup(agent,g.label,g.items,g.fullProject,false,DSP_CLEAN||i===0)));
    // 单任务会话统一收进一个「未分类任务」组，默认折叠（批量模式展开 selectable）。
    if(uncLive.length)list.append(dspGroup(agent,'未分类任务',uncLive,'',false,DSP_CLEAN?true:false,
      agent.exe+'|__unclassified'));
    // 已归档全部收进列表底部的独立分区：不再跟活跃项目平铺在同一条列表里。
    const ar=shown;
    const archTotal=ar.reduce((n,g)=>n+g.items.length,0)+uncShown.length;
    if(ar.length||uncShown.length){
      const box=dspArchiveSection(agent,archTotal,false,deletable.length,DSP_CLEAN);
      ar.forEach((g,i)=>box.body.append(
        dspGroup(agent,g.label,g.items,g.fullProject,true,DSP_CLEAN?true:i===0,
          agent.exe+'|__archived|'+g.key,true)));
      // 没有项目的已归档单任务也在区里，跟活跃的未分类任务各记各的折叠状态。
      if(uncShown.length)box.body.append(
        dspGroup(agent,'未分类任务',uncShown,'',true,DSP_CLEAN,
          agent.exe+'|__unclassified-archived',true));
      list.append(box.el);
    }
    list.scrollTop=DSP_NEW?0:keep;
    DSP_NEW=false;
  }
  updateDspBatch();
  if(!DSP_CLEAN&&Date.now()-DSP_AT>30000&&!DSP_LOADING)requestSessions();
}
function openDSession(agent,row){
  if(dchatOpen&&DSCHAT)draftFlush('dchat');  // 切走前先把上一条会话的草稿落盘
  DSCHAT={agent,row,meta:{},canDispatch:row.can_dispatch!==false};
  cLabel('dchat','派发');
  dchatOpen=true;dchatKey=agent.exe+'|'+row.id;
  dchatMsgs=[];dchatIds=new Set();dchatTotal=0;dchatHasMore=false;dchatLoading=true;
  dchatLive=null;
  DCHAT_PENDING='';DCHAT_REFRESHING=false;
  mpReset('dchat');mpSyncChip('dchat');
  DRAFT_SUSPEND++;
  try{cValue('dchat','');attClear('dchat');}finally{DRAFT_SUSPEND--;}
  render();
  draftRestore('dchat');  // 回到这条会话：上次没发出去的文本/附件放回来
  postObj({cmd:'sessionOpen',exe:agent.exe,session:row.id,offset:0,limit:50});
}
function renderDchatHeader(){
  if(!DSCHAT)return;
  const row=DSCHAT.row,agent=DSCHAT.agent,m=DSCHAT.meta||{};
  $('dchatTitle').textContent=m.sessionTitle||m.title||row.title||'会话';
  $('dchatStage').textContent=LABEL[row.stage]||'';
  $('dchatStage').style.color=COLOR[row.stage]||'';
  $('dchatMeta').textContent=(agent.name||agent.exe||'')
    // 宿主自动生成的临时工作区（日期目录）不当项目名露出来，按单任务处理。
    +(dspHasProject(row.project)&&!row.generated?' · '+dspProjectName(row.project):'');
  // 顶栏不再报「共 N 条」：条数没信息量，位置让给「产物与文件」入口
  //（用户 2026-11-19）；计数移到面板头部，与手机页同口径。
  $('dchatText').placeholder=DSCHAT.canDispatch
    ?'写一句任务，派到这个会话…'
    :'这个 Agent 暂不支持手机/桌面派发，记录只读';
  cLabel('dchat',dchatTotal?'派发':'派首条');
  $('dchatText').disabled=!DSCHAT.canDispatch;
  $('dchatAttach').disabled=!DSCHAT.canDispatch;
  mpSyncChip('dchat');mpRenderPanel('dchat');
  if(!DSCHAT.canDispatch)
    cNotice('dchat','只读：该 Agent 的派发通道未开通；记录仍可查看。');
  else if(!dchatNoticePin())
    cNotice('dchat','');
  cSync('dchat');
}
function paintDchat(mode,prevH,prevTop){
  const list=$('dchatList');list.replaceChildren();
  const m=DSCHAT&&DSCHAT.meta||{};
  if(!dchatMsgs.length){
    const e=document.createElement('div');e.className='chatempty';
    e.textContent=(m.supported===false)
      ?(m.error||'暂不支持聊天记录查看'):'这条会话还没有对话记录';
    list.append(e);
  }else{
    dchatMsgs.forEach(msg=>list.append(bubble(msg)));
  }
  renderDLive();
  if(mode==='init'){
    list.scrollTop=list.scrollHeight;
    requestAnimationFrame(()=>{list.scrollTop=list.scrollHeight;
      requestAnimationFrame(()=>{list.scrollTop=list.scrollHeight;});});
  }else if(mode==='older'){
    list.scrollTop=prevTop+(list.scrollHeight-prevH);
  }
  renderDchatHeader();
}
window.__setSessionChat=function(p){
  if(!dchatOpen||!DSCHAT||!p||!p.sessionId||p.sessionId!==DSCHAT.row.id)return;
  DSCHAT.meta=p;
  dchatTotal=p.total||0;
  dchatLive=p.live||null;
  const msgs=p.messages||[];
  const list=$('dchatList');
  const prevH=list.scrollHeight,prevTop=list.scrollTop;
  if((p.offset||0)>0){
    const fresh=msgs.filter(m=>!dchatIds.has(msgKey(m)));
    fresh.forEach(m=>dchatIds.add(msgKey(m)));
    dchatMsgs=fresh.concat(dchatMsgs);
    paintDchat('older',prevH,prevTop);
  }else{
    // 乐观回显（发送时先上屏的 _echo 气泡）：服务端同文的 user 消息到了才撤。
    const echos=dchatMsgs.filter(m=>m._echo&&
      !msgs.some(s=>s.role==='user'&&s.text===m.text));
    dchatMsgs=msgs.slice().concat(echos);
    dchatIds=new Set(dchatMsgs.map(msgKey));
    paintDchat('init');
  }
  dchatLoading=false;
  dchatHasMore=dchatMsgs.length<dchatTotal;
  if(DCHAT_REFRESHING){
    DCHAT_REFRESHING=false;
    cNotice('dchat','');
  }
  renderDchatHeader();
  renderDLive();  // 翻页/复推都要把实时行摆回末尾
};
// —— 模型选择（对齐 ZCode remote v4）：胶囊「选择模型 ⌄」/「模型名 档位 ⌄」；
// 一级面板＝‹ 上一步 + 供应商行（立方体图标+名+API 徽标+✓/›）+ 底部「管理模型」，
// 二级＝「模型」分组 + 模型行 + 思考强度滑杆（0＝跟随会话）。两个聊天面共用一套
// 状态机，按前缀（'dchat' / 'chat'）区分。空目录 / 非 ZCode / 只读会话整块隐藏。
const MP_LVL_LABELS={off:'关',minimal:'极低',low:'极低',medium:'低',high:'中',xhigh:'极高',max:'最高',adaptive:'自适应'};
const MP_CUBE_SVG='<svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round"><path d="M12 2.5 20.5 7v10L12 21.5 3.5 17V7L12 2.5Z"/><path d="M3.5 7 12 11.7 20.5 7"/><path d="M12 11.7V21.5"/></svg>';
const MP={};
function mpCtx(prefix){
  if(!MP[prefix])MP[prefix]={open:false,level:'providers',provider:null,sel:null};
  return MP[prefix];
}
function mpModels(){return (STATE.dispatch||{}).models||[];}
// 会话当前宿主：模型目录按它分流。ZCode 读个人供应商目录（models），
// OpenSquilla 读桥从网关 models.list 推来的账（osqModels）——混用会把
// 套餐模型列进 ZCode 会话（选了必被拒），反之亦然。
function mpExe(prefix){
  if(prefix==='dchat')return (DSCHAT&&DSCHAT.agent&&DSCHAT.agent.exe)||'';
  return (CHAT&&CHAT.agentExe)||'';
}
function mpListFor(prefix){
  const d=STATE.dispatch||{};
  const e=mpExe(prefix);
  if(e==='OpenSquilla.exe')return d.osqModels||[];
  if(e==='DeepSeek Harness.exe')return d.dshModels||[];
  return d.models||[];
}
// 目录里某个模型的元数据（DSH 的 details：{name,efforts,defaultEffort}）。
// 别的宿主没有这一层，返回 null，调用方各自走旧口径。
function mpDetail(prefix,providerId,modelId){
  const list=mpListFor(prefix);
  for(const p of list){
    if(p&&p.providerId===providerId&&p.details)return p.details[modelId]||null;
  }
  return null;
}
function mpThoughts(prefix){
  // 思考强度只有 ZCode 通道吃 options.reasoningLevel；OpenSquilla 的档位
  // 是另一套值域（minimal/…/adaptive），网关 patch 又不校验（实测瞎写也
  // 收），宁可不给也不假答应——滑杆藏掉，一律跟随会话。
  if(prefix!==undefined&&mpExe(prefix)==='OpenSquilla.exe')return [];
  // DSH：档位由所选模型的适配器公布（每个模型不一样：magpie 的 trae-cn/* 只有
  // low/high/xhigh/max，tr 的 glm-5.3-flash 多一个 off）。目录里没带 details
  // （插件旧版）才退回固定五档。
  if(prefix!==undefined&&mpExe(prefix)==='DeepSeek Harness.exe'){
    const sel=MP[prefix]&&MP[prefix].sel;
    if(!sel)return [];
    const d=mpDetail(prefix,sel.providerId,sel.modelId);
    if(d&&d.efforts&&d.efforts.length)return d.efforts.map(e=>e.id);
    return [];
  }
  return (STATE.dispatch||{}).thoughtLevels||
    ['low','medium','high','xhigh','max'];
}
function mpReset(prefix){MP[prefix]={open:false,level:'providers',provider:null,sel:null};}
// 胶囊只要有会话就显示——用户要看的是"这条会话在用什么模型"，跟能不能在这里
// 切模型是两件事：非 ZCode（或没配个人供应商目录）时只报当前模型，不列可选。
function mpActive(prefix){
  if(prefix==='dchat')return !!(dchatOpen&&DSCHAT&&DSCHAT.canDispatch&&DSCHAT.agent);
  return !!(CHAT&&CHAT.agentExe);
}
// 有没有可切换的模型目录：ZCode 个人供应商 / OpenSquilla 网关目录（桥在线才有）/
// DSH 目录（插件读 ctx.llm 推来，宿主开着才有）。
function mpSwitchable(prefix){
  if(!mpListFor(prefix).length)return false;
  const e=mpExe(prefix);
  return e==='ZCode.exe'||e==='OpenSquilla.exe'||e==='DeepSeek Harness.exe';
}
// 这一家的切换是不是「会话级」（改了之后下一轮就用它，不再是派发一次性 override）。
// 只有 DSH 走这条：它的模型本来就是会话级持久状态（日志里一条 model/selection）。
function mpSessionLevel(prefix){return mpExe(prefix)==='DeepSeek Harness.exe';}
// 当前会话在用的模型（宿主记的显示名）。读不到就空，胶囊退回「选择模型」。
function mpCurModel(prefix){
  if(prefix==='dchat')return (DSCHAT&&DSCHAT.meta&&DSCHAT.meta.model)||'';
  return (CHAT&&CHAT.model)||'';
}
function mpSyncChip(prefix){
  const $chip=$(prefix+'ModelChip'),$panel=$(prefix+'ModelPanel');
  const on=mpActive(prefix);
  $chip.hidden=!on;
  if(!on){$panel.hidden=true;return;}
  const sel=(MP[prefix]||{}).sel;
  const cur=mpCurModel(prefix);
  $(prefix+'ModelLabel').textContent=sel?sel.modelId:(cur||'选择模型');
  const lvl=$(prefix+'ModelLvl');
  lvl.hidden=!(sel&&sel.level);
  if(sel&&sel.level)lvl.textContent=MP_LVL_LABELS[sel.level]||sel.level;
}
function mpSvgRow(iconHtml,text,tail,on,onclick){
  const row=document.createElement('button');row.className='mprow';
  const ico=document.createElement('span');ico.className='mpico';
  ico.innerHTML=iconHtml||'';
  const name=document.createElement('span');name.className='mpname';
  name.textContent=text;
  row.append(ico,name);
  if(tail){const b=document.createElement('span');b.className='badge';
    b.textContent=tail;row.append(b);}
  const mark=document.createElement('span');
  mark.className=on?'check':'fwd';
  mark.textContent=on?'✓':'›';
  row.append(mark);
  row.onclick=onclick;
  return row;
}
function mpTextRow(text,on,onclick){
  const row=document.createElement('button');row.className='mprow';
  const name=document.createElement('span');name.className='mpname';
  name.textContent=text;
  const mark=document.createElement('span');mark.className='check';
  mark.textContent=on?'✓':'';
  row.append(name,mark);
  row.onclick=onclick;
  return row;
}
function mpRenderPanel(prefix){
  const ctx=MP[prefix],$panel=$(prefix+'ModelPanel');
  if(!ctx||!ctx.open||!mpActive(prefix)){$panel.hidden=true;return;}
  $panel.hidden=false;
  $(prefix+'MpBack').hidden=ctx.level==='providers'&&!ctx.provider;
  const list=$(prefix+'MpList'),
        foot=$(prefix+'MpFoot'),thought=$(prefix+'MpThought'),
        commit=$(prefix+'MpCommit');
  list.replaceChildren();
  thought.hidden=true;
  commit.hidden=true;
  if(ctx.level==='providers'){
    foot.hidden=false;
    const curModel=mpCurModel(prefix);
    const switchable=mpSwitchable(prefix);
    // 切得动就不挂整行说明（提示过重）；切不动才说明原因。
    foot.hidden=switchable;
    foot.textContent=switchable?'':'当前宿主不支持在 RMC 里切换模型';
    list.append(mpTextRow(curModel?('会话当前 · '+curModel):'会话当前（不切换）',!ctx.sel,()=>{
      ctx.sel=null;ctx.open=false;mpSyncChip(prefix);$panel.hidden=true;
    }));
    if(!switchable)return;
    mpListFor(prefix).forEach(p=>{
      list.append(mpSvgRow(MP_CUBE_SVG,p.name||p.providerId,
        mpExe(prefix)==='OpenSquilla.exe'?'网关':'API',
        ctx.sel&&ctx.sel.providerId===p.providerId,
        ()=>{ctx.provider=p;ctx.level='models';mpRenderPanel(prefix);}));
    });
  }else{
    foot.hidden=true;
    const sec=document.createElement('div');sec.className='mpsec';
    sec.textContent='模型';
    list.append(sec);
    (ctx.provider&&ctx.provider.models||[]).forEach(mid=>{
      // DSH 目录带 details.name（适配器给的显示名，如 "DeepSeek-V4.1-Flash
      // (Max) · Trae CN"）；其余宿主没有这一层，仍按 id 显示。
      const d=ctx.provider.details&&ctx.provider.details[mid];
      list.append(mpTextRow(d&&d.name?d.name:mid,
        ctx.sel&&ctx.sel.providerId===ctx.provider.providerId&&
        ctx.sel.modelId===mid,
        ()=>{
          // 换模型要把档位重算：不同模型公布的强度值域不一样（off 只有部分
          // 模型有），留着上一个模型的 level 会选出一个不存在的档。
          const prev=ctx.sel&&ctx.sel.level;
          ctx.sel={providerId:ctx.provider.providerId,modelId:mid,level:null};
          const lv=mpThoughts(prefix);
          if(prev&&lv.indexOf(prev)>=0)ctx.sel.level=prev;
          else if(d&&d.defaultEffort&&lv.indexOf(d.defaultEffort)>=0)
            ctx.sel.level=d.defaultEffort;
          mpRenderPanel(prefix);mpSyncChip(prefix);
        }));
    });
    if(ctx.sel&&mpThoughts(prefix).length){
      thought.hidden=false;
      const lv=mpThoughts(prefix),chips=$(prefix+'MpChips');
      chips.replaceChildren();
      const d0=mpDetail(prefix,ctx.sel.providerId,ctx.sel.modelId);
      const nm={};((d0&&d0.efforts)||[]).forEach(e=>{nm[e.id]=e.name||e.id;});
      const mk=(label,val)=>{
        const b=document.createElement('button');b.type='button';
        b.className='mpchip'+(((ctx.sel.level||'')===val)?' on':'');
        b.textContent=label;
        b.onclick=()=>{
          if(((ctx.sel.level||'')===val))return;
          ctx.sel.level=val||null;
          mpCommitModel(prefix);  // 点强度 = 直接切
        };
        chips.append(b);
      };
      mk('默认','');
      lv.forEach(id=>mk(nm[id]||MP_LVL_LABELS[id]||id,id));
      $(prefix+'MpTVal').textContent=ctx.sel.level
)HTML") + QString::fromUtf8(R"HTML(        ?(nm[ctx.sel.level]||MP_LVL_LABELS[ctx.sel.level]||ctx.sel.level):'默认';
    }
    // DSH 走「会话级切换」：一个模型选中后多给一颗提交键，点了立刻改会话本身；
)HTML") + QString::fromUtf8(R"HTML(    // 派发时的那颗「一次性 override」照旧保留（两条语义不混在一个点击上）。
    if(ctx.sel&&mpSessionLevel(prefix)){
      commit.hidden=false;
      commit.textContent='设为当前模型';
    }
  }
}
function mpPicked(prefix){
  const ctx=MP[prefix],sel=ctx&&ctx.sel;
  if(!sel)return null;
  const model={providerId:sel.providerId,modelId:sel.modelId};
  if(sel.level)model.options={reasoningLevel:sel.level};
  return model;
}
function mpToggle(prefix){
  const ctx=mpCtx(prefix);
  if(!mpActive(prefix))return;
  ctx.open=!ctx.open;
  if(ctx.open){fpClose();mpRenderPanel(prefix);}
  else $(prefix+'ModelPanel').hidden=true;
}
function dchatEchoPush(text){
  const id='echo-'+Date.now()+'-'+Math.random().toString(36).slice(2);
  dchatMsgs.push({id:id,role:'user',text:String(text||''),
    at:new Date().toISOString(),_echo:true});
  dchatIds.add(id);DCHAT_ECHO=id;
  paintDchat('init');
  return id;
}
function dchatEchoDrop(id){
  const i=dchatMsgs.findIndex(m=>m.id===id);
  if(i<0)return;
  dchatMsgs.splice(i,1);dchatIds.delete(id);paintDchat('init');
}
// 会话级切换（DSH）：下发 switchModel，结果走 __setDispatchResult 的
// control:'model' 分支。点思考强度 chip 即调用（不再拖滑杆 + 点提交键）。
function mpCommitModel(prefix){
  const ctx=MP[prefix];
  if(!ctx||!ctx.sel||!mpSessionLevel(prefix))return;
  const exe=mpExe(prefix);
  const sid=prefix==='dchat'?(DSCHAT?DSCHAT.row.id:''):chatSid();
  if(!exe||!sid)return;
  const model=ctx.sel;
  ctx.open=false;$(prefix+'ModelPanel').hidden=true;
  postObj({cmd:'switchModel',exe:exe,session:sid,
    providerId:model.providerId,modelId:model.modelId,
    level:model.level||''});
}
// 面板事件接线：两个聊天面共用一套生成器（id 按前缀区分）。
['dchat','chat'].forEach(prefix=>{
  $(prefix+'ModelChip').onclick=()=>mpToggle(prefix);
  $(prefix+'MpBack').onclick=()=>{
    const ctx=MP[prefix];ctx.level='providers';mpRenderPanel(prefix);};
)HTML") + QString::fromUtf8(R"HTML(  // 会话级切换（DSH）：点了立刻下发 switchModel，回执走 __setDispatchResult
  // 的 control:'model' 分支。与派发的那颗「一次性 override」互不影响。
  $(prefix+'MpCommit').onclick=()=>mpCommitModel(prefix);
});
// ---------- 活会话/运行态（2026-11-20）----------
// 宿主插件每 5s 报一次「这个宿主里打开的会话 + 正在跑的会话」，native 按 exe
// 分组塞进 STATE.dispatch.live。聊天页据此：输入框空着时发送键变「停止」，
// 有正文时发送＝插话（并进当前这一轮，不另起一轮）。
function liveFor(exe){
  const l=(STATE.dispatch||{}).live||{};
  if(!exe)return null;
  if(l[exe])return l[exe];
  // 大小写兜底：native 按 payload 原文存，页面拿到的 exe 可能来自另一条账。
  const want=String(exe).toLowerCase();
  for(const k in l){if(String(k).toLowerCase()===want)return l[k];}
  return null;
}
function liveIsOpen(exe,id){
  const v=liveFor(exe);
  return v?v.open.indexOf(id)>=0:true;  // 没报账＝不做判断（老宿主放行）
}
function liveIsRunning(exe,id){
  const v=liveFor(exe);
  return !!(v&&id&&v.running.indexOf(id)>=0);
}
function chatExe(){return (CHAT&&(CHAT.agentExe||CHAT.agent))||'';}
// 聊天页的**会话 id**：chatOpenedId 是待办工单 id（chatStateFor 的 id 字段），
// 跟宿主上报的会话 id 不是一回事。停止/插话/活会话判定一律用 sessionId，
// 用 chatOpenedId 会永远匹配不上（2026-11-20 用户报「停止生成没有」的真因）。
function chatSid(){return (CHAT&&CHAT.sessionId)||chatOpenedId;}
function dchatExe(){return (DSCHAT&&DSCHAT.agent&&DSCHAT.agent.exe)||'';}
// 这条会话此刻能不能「停」/「插话」：宿主报了运行中才算。
function cRunning(prefix){
  if(prefix==='chat')return liveIsRunning(chatExe(),chatSid());
  return liveIsRunning(dchatExe(),DSCHAT?DSCHAT.row.id:'');
}
const C_STOP_SVG='<svg viewBox="0 0 24 24" fill="currentColor"><rect x="7" y="7" width="10" height="10" rx="2"/></svg>';
function sendDchat(){
  if(!dchatOpen||!DSCHAT||!DSCHAT.canDispatch)return;
  const exe=dchatExe(),sid=DSCHAT.row.id;
  const typed=$('dchatText').value.trim();
  const refs=attText('dchat');
  const t=typed?(refs?typed+'\n'+refs:typed):refs;
  const running=liveIsRunning(exe,sid);
  // 运行中的回合：输入框空着 → 这颗键是「停止」；有正文 → 发送＝插话。
  if(running&&!t){
    cBusy('dchat');cNotice('dchat','正在停止这一轮…');
    postObj({cmd:'control',action:'stop',exe:exe,session:sid});
    return;
  }
  if(!t)return;
  if(!liveIsOpen(exe,sid)){
    cNotice('dchat','这条会话没在 '+(DSCHAT.agent.name||'宿主')
      +' 里打开——先在那边点开它再派发','bad');
    return;
  }
  if(running){
    DCHAT_PENDING=typed;
    cBusy('dchat');cNotice('dchat','正在插话（并进当前这一轮，不另起一轮）…');
    postObj({cmd:'control',action:'steer',exe:exe,session:sid,text:t});
    return;
  }
  // DCHAT_PENDING 记**原文**（不含路径行）：回执回来要对上输入框里的内容。
  DCHAT_PENDING=typed;
  cBusy('dchat');
  // 先把消息画进对话（乐观回显），再等派发结果：发出去立刻看得到。
  dchatEchoPush(t);
  cValue('dchat','');
  cNotice('dchat','');
  const model=mpPicked('dchat');
  postObj({cmd:'dispatchSession',exe:exe,session:sid,
    project:DSCHAT.row.project||'',text:t,model:model||undefined});
}
window.__setDispatchResult=function(r){
  if(!dchatOpen||!DSCHAT)return;
  cSendReady('dchat',DSCHAT.canDispatch);
  if(r&&r.control==='model'){
    // 会话级换模型收场：不动草稿、不动附件——这条只改「下一轮用谁」。
    // 成功后胶囊立刻显示新模型（回执里带了 label），会话记录下一次轮询就换。
    if(r.ok){
      const label=r.model||'';
      if(label&&DSCHAT.meta)DSCHAT.meta.model=label;
      mpReset('dchat');mpSyncChip('dchat');
      cNotice('dchat','');  // 成功不弹大提示：胶囊已经显示新模型
      postObj({cmd:'sessionOpen',exe:dchatExe(),session:DSCHAT.row.id,offset:0,limit:50});
    }else{
      cNotice('dchat','没切成功：'+((r&&r.error)||'未知原因'),'bad');
      mpReset('dchat');mpSyncChip('dchat');
    }
    return;
  }
  if(r&&r.control==='stop'){
    cNotice('dchat',r.ok?'已停止这一轮':'没停下来：'+((r&&r.error)||'未知原因'),
      r.ok?'good':'bad');
    DCHAT_PENDING='';
    return;
  }
  if(r&&r.control==='steer'){
    if(r.ok){
      if($('dchatText').value===DCHAT_PENDING)cValue('dchat','');
      attClear('dchat');
      cNotice('dchat','已插话：并进当前这一轮，不再另起一轮','good');
    }else{
      cNotice('dchat','没插进去：'+((r&&r.error)||'未知原因')+'（草稿已保留）','bad');
    }
    DCHAT_PENDING='';
    return;
  }
  if(r&&r.ok){
    attClear('dchat');  // 附件已随正文派出去，chip 不能留在下一发
    // 派发成功：override 是一次性的，关面板并重置回「会话当前」。
    mpReset('dchat');mpSyncChip('dchat');$('dchatModelPanel').hidden=true;
    // 成功不再弹提示：消息已先在对话里上屏，立刻拉真记录替换本地回显。
    cNotice('dchat','');
    DCHAT_ECHO='';
    postObj({cmd:'sessionOpen',exe:dchatExe(),session:DSCHAT.row.id,offset:0,limit:50});
  }else{
    // 失败：撤掉先上屏的回显，正文放回输入框；附件保留（路径还在硬盘上）。
    if(DCHAT_ECHO)dchatEchoDrop(DCHAT_ECHO);
    DCHAT_ECHO='';
    if(!$('dchatText').value&&DCHAT_PENDING)cValue('dchat',DCHAT_PENDING);
    cNotice('dchat','没发出去：'+((r&&r.error)||'未知原因')+'（草稿已保留）','bad');
  }
  DCHAT_PENDING='';
};
function closeDSession(){
  if(dchatOpen&&DSCHAT)draftFlush('dchat');  // 退出会话：输入框文本/附件留作草稿
  dchatOpen=false;DSCHAT=null;dchatMsgs=[];dchatIds=new Set();dchatKey='';
  dchatLive=null;
  cSendReady('dchat',true);
  DRAFT_SUSPEND++;
  try{cValue('dchat','');attClear('dchat');}finally{DRAFT_SUSPEND--;}
  mpReset('dchat');mpSyncChip('dchat');
  if(FP.open&&FP.plane==='dchat')fpClose();
  render();
}
function render(){
  renderTop();
  renderLeft();
  renderTabs();
  const workView=activeTab==='work';
  const dispatchView=activeTab==='dispatch';
  const chatOn=workView&&!!(STATE.chat&&STATE.chat.id);
  const dchatOn=dispatchView&&dchatOpen;
  $('chat').hidden=!chatOn;
  $('work').hidden=!workView||chatOn;
  $('dispatch').hidden=!dispatchView||dchatOn;
  $('dchat').hidden=!dchatOn;
  // 面板跟着宿主页面走：聊天页被状态刷新关掉，上浮的文件面板不能独活。
  if(FP.open&&!(FP.plane==='dchat'?dchatOn:chatOn))fpClose();
  // 底部提示/批量条只属于待办列表：聊天页有自己的输入行，不再叠一条提示。
  $('foot').hidden=!workView||chatOn;
  $('events').hidden=activeTab!=='events';
  $('system').hidden=activeTab!=='system';
  $('keymap').hidden=activeTab!=='keymap';
  $('apps').hidden=activeTab!=='apps';
  $('guide').hidden=activeTab!=='guide';
  $('empty').hidden=true;
  if(dispatchView){
    if(dchatOn){renderDchatHeader();return;}
    renderDispatch();return;
  }
  if(activeTab==='events'){renderEvents();return;}
  if(activeTab==='system'){renderSystem();return;}
  if(activeTab==='keymap'){renderKeymap();return;}
  if(activeTab==='apps'){renderApps();return;}
  if(activeTab==='guide'){renderGuide();return;}
  if(!workView){
    return;
  }
  if(chatOn){renderChatFrame();return;}
  const rows=sorted();
  // 多选只保留当前筛选可见的项，Delete / 批量销账不会误伤被筛掉的卡。
  const visIds=new Set(rows.map(r=>r.id));
  multiSel.forEach(id=>{if(!visIds.has(id))multiSel.delete(id);});
  const wsort=$('wsort');if(wsort&&wsort.value!==sortMode)wsort.value=sortMode;
  renderChips();renderFilter();renderHealth();
  if(!rows.length){
    const filtered=!!filterExe||filterStage!=='all';
    $('empty').hidden=false;
    $('empty').querySelector('h3').textContent=
      filtered?'当前筛选下没有待办':'没有需要你处理的事';
    $('workGuide').hidden=filtered;
    $('workReset').hidden=!filtered;
    $('total').textContent=filtered?('0 / '+workerItems().length+' 件'):'0 件待办';
    $('list').replaceChildren();
    renderFoot();
    return;
  }
  $('workGuide').hidden=false;$('workReset').hidden=true;
  const totalOpen=workerItems().length;
  $('total').textContent=(filterStage!=='all'||rows.length!==totalOpen)
    ?(rows.length+' / '+totalOpen+' 件待办')
    :(rows.length+' 件待办');
  // 重名计数与 Qt 侧 whereHits 同一口径：agent|where 出现几次。
  WHERE_HITS={};
  rows.forEach(r=>{const k=agentName(r)+'|'+where(r);
    WHERE_HITS[k]=(WHERE_HITS[k]||0)+1;});
  // 增量刷新：整页不重载，滚动位置自己留着（原来每次 NavigateToString 都会回顶部）。
  const list=$('list');const keep=list.scrollTop;
  list.replaceChildren();
  rows.forEach(r=>list.append(row(r)));
  list.scrollTop=keep;
  renderFoot();
}

// ---------- 整窗 chrome：顶栏 ----------
function renderTop(){
  const on=!!HEADER.listening;
  // 监听态只画一颗点（胶囊与文字已去掉）：tooltip 跟着状态说清「点一下会发生什么」。
  $('listenPill').className='pill'+(on?' on':'');
  $('listenDot').className='dot'+(on?' on':'');
  const pill=$('listenPill');
  pill.title=on?'监听中：点一下停止监听':'未监听：点一下开始监听';
  pill.setAttribute('aria-label',on?'监听中，点击停止':'未监听，点击开始');
  // 最大化/还原是同一颗键上的两个图标（.gmax / .grest），切 class 而不是换字。
  $('wMax').classList.toggle('maxed',!!HEADER.maximized);
}
// ---------- 左栏：下拉原地更新，开着下拉时不被 5 秒刷新关掉 ----------
function setSel(el,opts,value,enabled){
  const sig=JSON.stringify(opts);
  if(el.dataset.sig!==sig){
    el.dataset.sig=sig;
    el.replaceChildren();
    opts.forEach(o=>{const op=document.createElement('option');
      op.value=o.id;op.textContent=o.name;el.append(op);});
  }
  if(enabled!==undefined) el.disabled=!enabled;
  if(document.activeElement!==el && el.value!==value) el.value=value;
}
// 短名：独立面板一行要挤三个按钮，长标签会被截成「本地 Q」。
const BACKENDS=[{id:'hotkey',name:'转发'},
  {id:'sensevoice',name:'SenseVoice'},{id:'qwen3',name:'Qwen3'},
  {id:'api',name:'云端 ASR'}];
const LLM_PRESETS=['mimo-v2.6-flash','mimo-v2.6-pro','gpt-4o-mini','deepseek-chat'];
function syncTalkBtn(rec){
  const b=$('vTalkBtn'); if(!b) return;
  const cls='vmic'+(rec?' rec':'');
  if(b.className!==cls) b.className=cls;
}
function closeVoicePops(){
  const a=$('vAsrPop'), l=$('vLlmPop');
  if(a)a.hidden=true;
  if(l)l.hidden=true;
  const am=$('vAsrMore'), lc=$('vLlmChip');
  if(am){am.classList.remove('on');am.setAttribute('aria-expanded','false');}
  if(lc){lc.classList.remove('on');lc.setAttribute('aria-expanded','false');}
}
function renderAsrPop(){
  const pop=$('vAsrPop'); if(!pop) return;
  const V=LEFT.voice||{}, cur=V.backend||'hotkey';
  const badge={hotkey:'转发',sensevoice:'本地',qwen3:'本地',api:'云端'};
  const names={hotkey:'转发快捷键',sensevoice:'本地 SenseVoice',qwen3:'本地 Qwen3-ASR',api:'云端 ASR'};
  let html='<div class="vsec">语音识别模型</div>';
  BACKENDS.forEach(o=>{
    const sel=o.id===cur;
    html+='<button type="button" class="vitem'+(sel?' sel':'')+'" data-k="'+o.id+'">'
      +'<span class="vname">'+names[o.id]+'</span><span class="vbadge">'+badge[o.id]+'</span>'
      +'<span class="vcheck">'+(sel?'✓':'')+'</span></button>';
  });
  html+='<div class="vsep"></div><button type="button" class="vitem vcfg" data-act="settings">模型设置…</button>';
  pop.innerHTML=html;
}
function renderLlmPop(){
  const pop=$('vLlmPop'); if(!pop) return;
  const W=LEFT.vpage||{}, on=!!W.chatMode, lm=W.llmModel||'mimo-v2.6-flash';
  let html='<div class="vsec">语言模型与对话</div>';
  html+='<button type="button" class="vitem'+(!on?' sel':'')+'" data-m="">'
    +'<span class="vname">关闭对话（只转写粘贴）</span><span class="vcheck">'+(!on?'✓':'')+'</span></button>';
  html+='<div class="vsep"></div>';
  const models=LLM_PRESETS.slice();
  if(lm && !models.includes(lm)) models.unshift(lm);
  models.forEach(m=>{
    const sel=on && m===lm;
    html+='<button type="button" class="vitem'+(sel?' sel':'')+'" data-m="'+m+'">'
      +'<span class="vname">'+m+'</span><span class="vcheck">'+(sel?'✓':'')+'</span></button>';
  });
  html+='<div class="vsep"></div><button type="button" class="vitem vcfg" data-act="settings">对话模型设置…</button>';
  pop.innerHTML=html;
}
function syncVoiceSend(){
  const s=$('vSend'); if(!s) return;
  const v=$('vTyped');
  s.disabled=!((v && v.value || '').trim());
}
function syncVoiceChip(){
  syncVoiceSend();
  const W=LEFT.vpage||{}, V=LEFT.voice||{};
  const on=!!W.chatMode, lm=W.llmModel||'mimo-v2.6-flash';
  const lc=$('vLlmChip');
  if(lc){
    const t=on?lm:'关闭对话', txt=lc.querySelector('.ltxt');
    if(txt && txt.textContent!==t)txt.textContent=t;
    const wantOff=!on;
    if(lc.classList.contains('off')!==wantOff)lc.classList.toggle('off',wantOff);
  }
)HTML") + QString::fromUtf8(R"HTML(  const bl={hotkey:'转发快捷键',sensevoice:'SenseVoice',qwen3:'Qwen3',api:'云端 ASR'}[V.backend||'hotkey']||'语音识别';
  const tb=$('vTalkBtn'), am=$('vAsrMore');
)HTML") + QString::fromUtf8(R"HTML(  if(tb){const tip='语音（当前：'+bl+'）：点击说话，再点结束';if(tb.title!==tip)tb.title=tip;}
  if(am){const tip='语音模型（当前：'+bl+'，点击更换）';if(am.title!==tip)am.title=tip;}
  if($('vAsrPop') && !$('vAsrPop').hidden)renderAsrPop();
  if($('vLlmPop') && !$('vLlmPop').hidden)renderLlmPop();
}
// 遥控器实体：键位坐标照 RemotePanel 的排布，灯态走 mode/lit/linked 三层。
const RPOS={0:[35,10,'○'],122:[35,40,'◎'],116:[35,70,'●'],38:[35,100,'↑'],
  37:[12,130,'←'],13:[35,130,'OK'],39:[58,130,'→'],40:[35,160,'↓'],
  27:[12,192,'↩'],93:[35,192,'☰'],36:[58,192,'⌂'],vol:[40,224,'']};
function buildRemote(){
  const dev=$('rDev');
  if(dev.children.length) return;
  Object.keys(RPOS).forEach(k=>{
    const [x,y,g]=RPOS[k];
    const b=document.createElement('span');
    b.className='rk'+(k==='vol'?' vol':'');
    b.dataset.vk=k;
    b.style.left=x+'px';b.style.top=y+'px';
    b.textContent=g;
    dev.append(b);});
}
const WAVE_MIC='<svg viewBox="0 0 24 24" width="16" height="16" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect x="9" y="2.5" width="6" height="11" rx="3" fill="currentColor" stroke="none"/><path d="M5.5 11a6.5 6.5 0 0 0 13 0M12 17.5V21"/></svg>';
function waveBars(el){
  if(el.dataset.wInit) return;
  el.dataset.wInit='1'; el.replaceChildren();
  const ico=document.createElement('span'); ico.className='w-ico'; ico.innerHTML=WAVE_MIC;
  const txt=document.createElement('span'); txt.className='w-txt';
  const bars=document.createElement('span'); bars.className='w-bars';
  for(let i=0;i<32;i++) bars.append(document.createElement('i'));
  el.append(ico,txt,bars);
}
function paintWave(el,level,rec,on){
  waveBars(el);
  const cls='wave'+(rec?' rec':(on?' on':''));
  if(el.className!==cls) el.className=cls;
  const label=rec?'录音中 · 再点结束':(on?'点击说话':'未开启监听');
  const txtEl=el.querySelector('.w-txt');
  if(txtEl.textContent!==label) txtEl.textContent=label;
  const t=Date.now()/90;
  const bs=el.querySelectorAll('.w-bars i');
  const maxH=Math.round((el.clientHeight||46)*0.62);
  for(let i=0;i<bs.length;i++){
    const idle=4+Math.round(10*Math.abs(Math.sin(i*0.55)));
    const h=rec?Math.max(3,Math.round(3+level*30*
      (0.35+0.65*Math.abs(Math.sin(i*0.5+t))))):idle;
    bs[i].style.height=Math.min(h,maxH)+'px';}
}
let litVk=0, litUntil=0;
function renderLeft(){
  const L=LEFT, V=L.voice||{}, P=L.picker||{}, R=L.remote||{}, W=L.vpage||{};
  $('lremote').hidden=!!L.form;
  $('lvoice').hidden=!L.form;
  // 语音卡
  setSel($('vBackend'),BACKENDS,V.backend||'hotkey');
  syncTalkBtn(!!HEADER.recording);
  syncVoiceChip();
  syncAgentMics();
  const st=$('vState');
  st.className='vstate'+(V.kind&&V.kind!=='dim'?' '+V.kind:'');
  st.replaceChildren();
  const s1=document.createElement('span');s1.textContent=V.status||'';st.append(s1);
  if(V.transcript){const tr=document.createElement('span');tr.className='tr';
    tr.textContent=V.transcript.length>40?V.transcript.slice(0,40)+'…':V.transcript;
    tr.title=V.transcript;st.append(tr);}
  $('vFoot').textContent=V.foot||'';
)HTML") + QString::fromUtf8(R"HTML(  $('vFoot').hidden=!V.footVisible;
  setSel($('pkAgent'),P.agents||[],P.agent||'');
  setSel($('pkMode'),P.modes||[],P.mode||'',P.modeEnabled);
  setSel($('pkAgent2'),(W.picker||{}).agents||[],(W.picker||{}).agent||'');
  setSel($('pkMode2'),(W.picker||{}).modes||[],(W.picker||{}).mode||'',
         (W.picker||{}).modeEnabled);
  paintWave($('vWave'),0,false,!!HEADER.listening);
  // 遥控器卡
  $('rBadge').textContent=R.badge||'待机';
  $('rState').textContent=R.state||'';
  $('rDot').className='dot'+(R.listening?' on':'');
  buildRemote();
  const mode=new Set(R.modeKeys||[]);
  const lit=Date.now()<litUntil?litVk:0;
  [...$('rDev').children].forEach(b=>{
    const vk=b.dataset.vk==='vol'?0:+b.dataset.vk;
    b.className='rk'+(b.dataset.vk==='vol'?' vol':'')+
      (mode.has(vk)?' mode':'')+((lit&&lit===vk)?' lit':'');});
  const leg=$('rLegend');
  const entries=R.entries||[];
  const lsig=JSON.stringify(entries)+ '|' + lit;
  if(leg.dataset.sig!==lsig){
    leg.dataset.sig=lsig;
    leg.replaceChildren();
    entries.forEach(e=>{
)HTML") + QString::fromUtf8(R"HTML(      const r=document.createElement('div');
      r.className='rl'+(e.infrared?' ir':'')+((lit&&lit===e.vk)?' lit':'');
      const g=document.createElement('span');g.className='g';
      // Qt 侧话筒/喇叭是矢量图标：web 用同形 SVG，别拿 VOL 三个字母挤图标列。
      if(e.glyph==='VOL'){g.innerHTML='<svg width="12" height="10" viewBox="0 0 12 10"><path d="M1 3.5h2.5L7 1v8L3.5 6.5H1z" fill="currentColor"/><path d="M8.5 3a3 3 0 0 1 0 4" stroke="currentColor" fill="none"/></svg>';}
      else if(!e.glyph){g.innerHTML='<svg width="10" height="12" viewBox="0 0 10 12"><rect x="3" y="0.5" width="4" height="6.5" rx="2" fill="currentColor"/><path d="M1.5 5.5v1a3.5 3.5 0 0 0 7 0v-1M5 10v1.5" stroke="currentColor" fill="none"/></svg>';}
      else{g.textContent=e.glyph;}
      const a=document.createElement('span');a.className='a';
      a.textContent=e.action||'';a.title=(e.label||'')+' · '+(e.action||'');
      r.append(g,a);leg.append(r);});
  }
  // 语音形态
)HTML") + QString::fromUtf8(R"HTML(  ['vDot1','vDot2'].forEach(id=>{const d=$(id);if(d)d.className='dot'+(HEADER.listening?' on':'');});
  const hist=W.history||[];
  const hs=JSON.stringify(hist);
  if($('vHist').dataset.sig!==hs){
    $('vHist').dataset.sig=hs;
    const keep=$('vHist').scrollTop;
    $('vHist').replaceChildren();
    hist.forEach(h=>{const d=document.createElement('div');
      // 收发分边：我说的靠右（正文色），Agent 回复靠左（强调色）。
      d.className='vh '+(h.in?'in':'out');
      d.textContent=h.t;d.title='点击复制';
      d.onclick=()=>postObj({cmd:'copy',text:h.full});
      $('vHist').append(d);});
    $('vHist').scrollTop=keep;
  }
  ['chatBtnCard'].forEach(id=>{const b=$(id);if(b)b.className='btn'+(W.chatMode?' toggled':'');});
}
// 20Hz 轻量通道：只动波形和按键灯，不重排页面。
window.__setLive=function(l){
  if(l.draft!==undefined)window.__draftTarget=l.draft||'';
  if(l.draft!==undefined||l.recording!==undefined){syncAgentMics(l.recording);}
  if(l.level!==undefined||l.recording!==undefined){
    const rec=l.recording!==undefined?l.recording:HEADER.recording;
    const lv=l.level||0;
    paintWave($('vWave'),lv,rec,!!HEADER.listening);
    syncTalkBtn(rec);
  }
  if(l.lit){litVk=l.lit;litUntil=Date.now()+350;renderLeft();}
};
// ---------- chrome 接线 ----------
$('listenPill').onclick=()=>postObj({cmd:'listen'});
$('hUpdate').onclick=()=>postObj({cmd:'update'});
$('hTheme').onclick=()=>postObj({cmd:'theme'});
$('hGuide').onclick=()=>postObj({cmd:'guide'});
$('wMin').onclick=()=>postObj({cmd:'winMin'});
$('wMax').onclick=()=>postObj({cmd:'winMax'});
$('wClose').onclick=()=>postObj({cmd:'winClose'});
// 边缘热区：按下就把方向交给 Qt 进系统缩放循环（鼠标抓住窗口边、跟着走）。
// 只在主按钮按下时发；触屏/右键不动。
document.querySelectorAll('.rz').forEach(el=>{
  el.addEventListener('mousedown',e=>{
    if(e.button!==0) return;
    e.preventDefault();e.stopPropagation();
    postObj({cmd:'winResize',dir:el.dataset.dir});
  });
});
$('topbar').addEventListener('mousedown',e=>{
  if(e.target.closest('button,select')) return;
  postObj({cmd:'winDrag'});});
$('topbar').addEventListener('dblclick',e=>{
  if(e.target.closest('button,select')) return;
  postObj({cmd:'winMaxToggle'});});
$('vBackend').onchange=e=>postObj({cmd:'vBackend',key:e.target.value});
$('vAsrMore').onclick=()=>{
  const pop=$('vAsrPop'), open=pop.hidden;
  closeVoicePops();
  if(open){renderAsrPop();pop.hidden=false;$('vAsrMore').classList.add('on');$('vAsrMore').setAttribute('aria-expanded','true');}
};
$('vLlmChip').onclick=()=>{
  const pop=$('vLlmPop'), open=pop.hidden;
  closeVoicePops();
  if(open){renderLlmPop();pop.hidden=false;$('vLlmChip').classList.add('on');$('vLlmChip').setAttribute('aria-expanded','true');}
};
$('vAsrPop').onclick=e=>{
  const b=e.target.closest('[data-k],[data-act]'); if(!b)return;
  closeVoicePops();
  if(b.dataset.act==='settings')postObj({cmd:'vSettings'});
  else postObj({cmd:'vBackend',key:b.dataset.k});
};
$('vLlmPop').onclick=e=>{
  const b=e.target.closest('[data-m],[data-act]'); if(!b)return;
  closeVoicePops();
  if(b.dataset.act==='settings'){postObj({cmd:'vSettings'});return;}
  postObj({cmd:'setLlmModel',model:b.dataset.m||''});
};
document.addEventListener('pointerdown',e=>{
  if(!e.target.closest('.vsplit') && !e.target.closest('.lwrap'))closeVoicePops();
},true);
document.addEventListener('keydown',e=>{if(e.key==='Escape')closeVoicePops();});
window.addEventListener('blur',e=>{if(e.target===window)closeVoicePops();});
$('vSettings').onclick=()=>postObj({cmd:'vSettings'});
$('vSettings2').onclick=()=>postObj({cmd:'vSettings'});
$('vMain').onclick=()=>postObj({cmd:'vMain'});
$('vWave').onclick=()=>postObj({cmd:'vWave'});
$('vTalkBtn').onclick=()=>postObj({cmd:'vWave'});
['dchat','chat'].forEach(p=>{
  const b=$(p+'Mic');
  if(b)b.onclick=()=>postObj({cmd:'agentMic',target:p});
});
$('pkAgent').onchange=e=>postObj({cmd:'pkAgent',id:e.target.value});
$('pkMode').onchange=e=>postObj({cmd:'pkMode',id:e.target.value});
$('pkAgent2').onchange=e=>postObj({cmd:'pkAgent',id:e.target.value});
$('pkMode2').onchange=e=>postObj({cmd:'pkMode',id:e.target.value});
$('toRemote').onclick=()=>postObj({cmd:'leftForm',voice:false});
$('btSet').onclick=()=>postObj({cmd:'bt'});
$('vToMain').onclick=()=>postObj({cmd:'leftForm',voice:true});
$('vSend').onclick=()=>{const t=$('vTyped').value;
  if(t.trim()){postObj({cmd:'vTyped',text:t});$('vTyped').value='';syncVoiceSend();}};
$('vTyped').addEventListener('input',()=>syncVoiceSend());
$('vTyped').addEventListener('keydown',e=>{
  if(e.key==='Enter'){const t=e.target.value;
    if(t.trim()){postObj({cmd:'vTyped',text:t});e.target.value='';syncVoiceSend();}}});
syncVoiceSend();
['chatBtnCard'].forEach(id=>{const b=$(id);if(b)b.onclick=()=>postObj({cmd:'chatToggle',on:!((LEFT.vpage||{}).chatMode)});});
$('evClear').onclick=()=>post('clearLog');
$('multi').onclick=()=>{multiMode=!multiMode;multiSel.clear();render();};
$('selAllVis').onclick=()=>{
  const vis=visible().filter(i=>!i.done);
  const allSel=vis.length>0&&vis.every(i=>multiSel.has(i.id));
  vis.forEach(i=>{if(allSel)multiSel.delete(i.id);else multiSel.add(i.id);});
  render();
};
$('wsort').onchange=e=>{
  sortMode=e.target.value||'priority';
  try{localStorage.setItem('workSortMode',sortMode);}catch(_){}
  render();
};
$('ackBatch').onclick=()=>{
  const vis=new Set(visible().map(i=>i.id));
  multiSel.forEach(id=>{if(vis.has(id))post('ack',id);});
  multiSel.clear();render();};
$('chatRestart').onclick=()=>{
  if(confirm('重启 ZCode 桌面？会中断它里面正在跑的其它轮次；重启后打开会话即可看到派发消息全文。'))
    postObj({cmd:'restartZcode'});
};
$('workGuide').onclick=()=>{activeTab='guide';render();};
$('workReset').onclick=()=>{filterStage='all';filterExe='';multiSel.clear();render();};
// 系统/映射/应用页的动作按钮：状态机全在 Qt 侧，这里只发命令。
$('sysRefresh').onclick=()=>postObj({cmd:'sysRefresh'});
$('sysBridge').onclick=()=>postObj({cmd:'sysBridge'});
$('sysUpgrade').onclick=()=>postObj({cmd:'sysUpgrade'});
$('sysOpenDir').onclick=()=>postObj({cmd:'sysOpenDir'});
$('kmProfiles').onclick=()=>postObj({cmd:'keyProfiles'});
$('kmReload').onclick=()=>postObj({cmd:'keyReload'});
$('apAdd').onclick=()=>apOpenForm();
$('apRestore').onclick=()=>apOpenConfirm('restore');
$('apRescan').onclick=()=>postObj({cmd:'appRescan'});
$('apEdit').onclick=apToggleEdit;
$('apDClose').onclick=apClose;
$('apCancel').onclick=apClose;
$('apSave').onclick=apSaveForm;
$('apConfirmBtn').onclick=apConfirmSubmit;
$('apBrowse').onclick=()=>postObj({cmd:'appPickFile'});
$('apFilter').oninput=e=>{
  AP_EDIT.filter=e.target.value||'';
  const c=$('apFilterClear'); if(c) c.hidden=!AP_EDIT.filter;
  apRenderSources();
};
$('apFilterClear').onclick=()=>{
  AP_EDIT.filter=''; $('apFilter').value='';
  $('apFilterClear').hidden=true;
  apRenderSources(); $('apFilter').focus();
};
$('apName').oninput=()=>{apSetFieldError('apNameErr','');apValidate();};
$('apPath').oninput=()=>{
  apSetFieldError('apPathErr','');apValidate();
  apUpdateSelection();apUpdatePicked();
};
$('apSrcList').onscroll=apUpdateFade;
document.querySelectorAll('#apForm .aptab').forEach(b=>{
  b.onclick=()=>apSetSource(b.dataset.src);
});
$('apMask').onclick=e=>{if(e.target===$('apMask'))apClose();};
$('dspRefresh').onclick=()=>requestSessions(true);
$('dspTrash').onclick=openTrash;
$('dspBatchToggle').onclick=()=>{
  if(DSP_DELETING)return;
  DSP_CLEAN=!DSP_CLEAN;DSP_DEL_SEL.clear();DSP_SIG='';
  // 批量和回收站两面互斥：进批量就退回收站面，反之也一样。
  if(DSP_CLEAN)DSP_TRASH_OPEN=false;
  $('dspList').scrollTop=0;$('dspNotice').hidden=true;
  render();
};
$('dspBatchCancel').onclick=()=>{
  if(DSP_DELETING)return;
  DSP_CLEAN=false;DSP_DEL_SEL.clear();DSP_SIG='';render();
};
$('dspCheckAll').onclick=()=>{
  if(DSP_DELETING)return;
  const rows=dspDeletableRows(dspCurrentAgent());
  if(rows.length&&DSP_DEL_SEL.size===rows.length)DSP_DEL_SEL.clear();
  else rows.forEach(r=>DSP_DEL_SEL.add(DSP_SELECTED+'|'+r.id));
  DSP_SIG='';render();
};
$('dspDelete').onclick=()=>{
  if(DSP_DELETING)return;
  const agent=dspCurrentAgent();if(!agent)return;
  const pairs=dspDeletableRows(agent)
    .filter(r=>DSP_DEL_SEL.has(agent.exe+'|'+r.id))
    .map(row=>({agent,row}));
  if(pairs.length)deleteRows(pairs);
};
$('dchatBack').onclick=closeDSession;
$('dchatRefresh').onclick=()=>{
  if(!DSCHAT)return;
  DCHAT_REFRESHING=true;
  cNotice('dchat','正在刷新记录…');
  postObj({cmd:'sessionOpen',exe:DSCHAT.agent.exe,session:DSCHAT.row.id,
    offset:0,limit:50});
};
$('dchatSend').onclick=sendDchat;
// 📎：本机文件走 native 系统对话框（页面拿不到本机路径），选完回推 __setFiles。
$('dchatAttach').onclick=()=>postObj({cmd:'pickFiles',plane:'dchat'});
$('dchatText').addEventListener('keydown',e=>{
  if(e.key==='Enter'&&!e.shiftKey&&!e.isComposing&&e.keyCode!==229){
    e.preventDefault();sendDchat();}
});
$('dchatText').addEventListener('input',()=>{cSync('dchat');draftTouch('dchat');});
$('dchatList').addEventListener('scroll',()=>{
  const list=$('dchatList');
  if(list.scrollTop<80&&dchatHasMore&&!dchatLoading&&DSCHAT){
    dchatLoading=true;
    postObj({cmd:'sessionOlder',exe:DSCHAT.agent.exe,
      session:DSCHAT.row.id,offset:dchatMsgs.length,limit:50});
  }
});
document.addEventListener('keydown',e=>{
  // 快捷键只属于待办页：Qt 侧事件流是 NoSelection/NoFocus，别的页也不接。
  if(activeTab!=='work' || !selected) return;
  if(STATE.chat&&STATE.chat.id) return;  // 聊天页有自己的 Enter 发送
  if(e.target && (e.target.tagName==='INPUT'||e.target.tagName==='TEXTAREA')) return;
  if(!visible().some(i=>i.id===selected)) return;  // 被筛选隐藏的卡不响应快捷键销账
  if(e.key==='Enter'){post(window.ZC_NOTICE?'raiseZcode':'open',selected);}
  else if(e.key==='Delete'){
    if(multiMode){multiSel.forEach(id=>post('ack',id));
      multiSel.clear();render();}
    else post('ack',selected);
  }
});
// ---------- 底部 composer：自增高 / 字符计数 / 发送态 / 状态行 ----------
// 两个聊天面（'dchat'、'chat'）共用一套 id 约定：Text/Send/Chars/Hint/Bar/Notice。
// cBusy/cSendReady 在派发请求被接受/回执前接管发送键，notice 仍由各自回执驱动。
const C_MAX=4000;  // 派发正文软上限：native 侧另有守卫，这里只提前提醒
// 发送键空闲态图标（纸飞机）；派发中整颗键只留文字。
const C_PLANE_SVG='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 12l16-7-6.3 16-2.9-6.4L4 12Z"/></svg>';
const C_SPIN_SVG='<svg class="cspin" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round"><path d="M12 3a9 9 0 1 1-9 9"/></svg>';
// ---------- 附件（桌面端）：本机路径直接引用，不复制文件 ----------
// 📎 走 native 的系统文件对话框（WebView2 的 HTML5 拖拽拿不到本机路径），
// 回推 __setFiles({plane,files:[{name,path,size}]})；这里只维护 chip 列表，
// 发送时把路径拼进正文，agent 按路径读。
const ATTS={dchat:[],chat:[]};
const ATT_ICON='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M14 3v5h5"/><path d="M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 2-2V8l-5-5Z"/></svg>';
function attList(p){return ATTS[p]||(ATTS[p]=[]);}
function attHas(p){return attList(p).length>0;}
function attFmt(n){
 if(n<1024)return n+'B';
 if(n<1048576)return (n/1024).toFixed(1)+'KB';
 return (n/1048576).toFixed(1)+'MB';
}
function attRender(p){
 const box=$(p+'Atts');if(!box)return;
 box.replaceChildren();
 attList(p).forEach(a=>{
  const el=document.createElement('div');el.className='catt';
  const ic=document.createElement('span');ic.className='ic';
  ic.innerHTML=ATT_ICON;el.appendChild(ic);
  const nm=document.createElement('b');nm.textContent=a.name;el.appendChild(nm);
  const sz=document.createElement('span');sz.className='sz';
  sz.textContent=attFmt(a.size);el.appendChild(sz);
  const x=document.createElement('button');x.className='x';x.textContent='×';
  x.setAttribute('aria-label','移除附件 '+a.name);
  x.onclick=()=>attDrop(p,a.id);
  el.appendChild(x);box.appendChild(el);
 });
 box.hidden=!attHas(p);
 cSync(p);
 draftTouch(p);  // 附件增删也进草稿（退出会话再回来还在）
}
function attDrop(p,id){
 const list=attList(p),i=list.findIndex(a=>a.id===id);
 if(i<0)return;
 list.splice(i,1);attRender(p);
}
function attClear(p){
  if(!ATTS[p]||!ATTS[p].length)return;
  ATTS[p]=[];attRender(p);
}
// ---------- 输入框草稿（文本 + 附件）：退出会话再回来不丢 ----------
// 用户 2027-01-02：输入框里写了一半的字和已附的文件，一退出会话就没了。
// 按会话（dchat:<exe>|<sessionId> / work:<待办 id>）存 localStorage；发送成功
// 才清，失败/退出都保留。桌面附件是本机路径引用，草稿只记元数据。
const DRAFT_STORE_KEY=String.fromCharCode(100,114,97,102,116,115,95,118,49);
let DRAFT_SUSPEND=0,DRAFT_TIMER=0,DRAFT_CACHE={};
try{const raw=localStorage.getItem(DRAFT_STORE_KEY);if(raw){
  const parsed=JSON.parse(raw);if(parsed&&typeof parsed==='object'&&!Array.isArray(parsed))DRAFT_CACHE=parsed;
}}catch(_){}
function composerDraftKey(prefix){
  if(prefix==='dchat')return (dchatOpen&&DSCHAT&&DSCHAT.row)
    ?'dchat:'+String((DSCHAT.agent&&DSCHAT.agent.exe)||'')+'|'+String(DSCHAT.row.id||''):'';
  if(prefix==='chat')return chatOpenedId?'work:'+String(chatOpenedId):'';
  return '';
}
function draftSnapshotOf(prefix){
  const ta=$(prefix+'Text');
  const atts=attList(prefix).map(a=>({
    id:a.id||a.path||'',name:a.name||'',size:a.size||0,path:a.path||''}));
  return {text:ta?ta.value:'',atts};
}
function draftPrune(){
  const keys=Object.keys(DRAFT_CACHE);
  if(keys.length<=40)return;
  keys.sort((a,b)=>((DRAFT_CACHE[a]&&DRAFT_CACHE[a].savedAt)||0)
    -((DRAFT_CACHE[b]&&DRAFT_CACHE[b].savedAt)||0));
  while(keys.length>40)delete DRAFT_CACHE[keys.shift()];
}
function draftPersistNow(){
  try{draftPrune();localStorage.setItem(DRAFT_STORE_KEY,JSON.stringify(DRAFT_CACHE));}catch(_){}
}
function draftWrite(prefix){
  if(DRAFT_SUSPEND>0)return;
  const key=composerDraftKey(prefix);
  if(!key)return;
  const s=draftSnapshotOf(prefix);
  if(s.text.trim()||s.atts.length){s.savedAt=Date.now();DRAFT_CACHE[key]=s;}
  else delete DRAFT_CACHE[key];
}
function draftTouch(prefix){
  draftWrite(prefix);
  if(DRAFT_TIMER)return;
  DRAFT_TIMER=setTimeout(()=>{DRAFT_TIMER=0;draftPersistNow();},200);
}
function draftFlush(prefix){
  draftWrite(prefix);
  if(DRAFT_TIMER){clearTimeout(DRAFT_TIMER);DRAFT_TIMER=0;}
  draftPersistNow();
}
function draftRestore(prefix){
  const key=composerDraftKey(prefix);
  if(!key)return;
  const d=DRAFT_CACHE[key];
  if(!d)return;
  DRAFT_SUSPEND++;
  try{
    cValue(prefix,String(d.text||''));
    const list=attList(prefix);list.length=0;
    (Array.isArray(d.atts)?d.atts:[]).forEach(a=>{
      if(!a||!a.path)return;
      list.push({id:a.id||a.path,name:a.name||'附件',size:a.size||0,path:a.path});
    });
    attRender(prefix);
  }finally{DRAFT_SUSPEND--;}
}
window.addEventListener('pagehide',()=>{
  if(dchatOpen&&DSCHAT)draftFlush('dchat');
  if(chatOpenedId)draftFlush('chat');
});
document.addEventListener('visibilitychange',()=>{
  if(!document.hidden)return;
  if(dchatOpen&&DSCHAT)draftFlush('dchat');
  if(chatOpenedId)draftFlush('chat');
});
function attAdd(p,files){
 if(!files||!files.length)return;
 const list=attList(p);
 files.forEach(f=>{
  if(!f||!f.path)return;
  if(list.some(a=>a.path===f.path))return;  // 同一个文件重复选＝忽略
  list.push({id:f.path,name:f.name||f.path.split(/[\\/]/).pop(),
    size:f.size||0,path:f.path});
 });
 attRender(p);
 if(list.length)cNotice(p,'已附上 '+list.length+' 个文件，发送时把路径交给 agent','good');
}
// 附件正文：**必须**带一条"先读再答、不许猜"的指令。只给路径时 agent 经常
// 拿不到内容就开始编（2026-11-18 用户点出这个根因：我拿到路径没读图就猜了
// 两轮）。路径本身还是必要的——宿主 CLI 只吃文本，读文件要它自己调 Read。
function attText(p){
 const list=attList(p);
 if(!list.length)return '';
 const head='【附件】'+list.length+' 个文件已保存在本机。请先用 Read 工具逐个读取'
)HTML") + QString::fromUtf8(R"HTML(  +'文件内容再回答；读不到或读取失败就直接说明，不要凭文件名或路径猜测内容。';
 return head+'\n'+list.map(a=>'请查看文件：'+a.path).join('\n');
}
)HTML") + QString::fromUtf8(R"HTML(// 📎 / 粘贴 回调：native 弹完对话框或写完盘回推。
window.__setFiles=function(o){
  if(!o||!o.plane||!ATTS[o.plane])return;
  if(o.error){cNotice(o.plane,'没存下来：'+o.error,'bad');return;}
  attAdd(o.plane,o.files||[]);
};
// ---------- 顶栏「产物与文件」面板（桌面）----------
// 手机页同名面板的桌面版：数据不进 5 秒整窗 state，问了才给（cmd=filesList
// → native lanInboxList → 回推 __setFilePanel）。行为按桌面习惯反过来：
// 左键＝本机打开（QDesktopServices），右键＝资源管理器里选中它；
// 手机上的「点行下载」在桌面上没意义——文件本来就在本机。
let FP={open:false,plane:'',data:null,err:''};
function fpFmt(n){return attFmt(n);}
function fpTime(iso){
 const t=Date.parse(iso||'');if(isNaN(t))return '';
 const d=new Date(t),n=new Date();
 const hm=String(d.getHours()).padStart(2,'0')+':'+String(d.getMinutes()).padStart(2,'0');
 if(d.toDateString()===n.toDateString())return hm;
)HTML") + QString::fromUtf8(R"HTML( n.setDate(n.getDate()-1);
 if(d.toDateString()===n.toDateString())return '昨天 '+hm;
 return (d.getMonth()+1)+'-'+String(d.getDate()).padStart(2,'0')+' '+hm;
)HTML") + QString::fromUtf8(R"HTML(}
function fpMeta(plane){
  if(plane==='dchat'&&DSCHAT)
    return {session:DSCHAT.row.id,project:DSCHAT.row.project||'',
      exe:DSCHAT.agent.exe};
)HTML") + QString::fromUtf8(R"HTML(  if(plane==='chat'&&CHAT)
    return {id:chatOpenedId,exe:CHAT.agentExe||''};
  return null;
}
function fpClose(){FP.open=false;FP.err='';$('fpPanel').hidden=true;}
function fpOpen(plane,anchor){
  if(FP.open&&FP.plane===plane){fpClose();return;}
  FP.plane=plane;FP.open=true;FP.err='';
  // 与模型面板互斥：两边都上浮在页面里，叠一块谁都读不了。
  ['dchat','chat'].forEach(p=>{if(MP[p])MP[p].open=false;$(p+'ModelPanel').hidden=true;});
  const panel=$('fpPanel');
  panel.innerHTML='';
  const ld=document.createElement('div');ld.className='fempty';
  ld.textContent='正在读产物与文件…';panel.append(ld);
  panel.hidden=false;
  const r=anchor.getBoundingClientRect();
  const w=Math.min(430,window.innerWidth*0.92);
  panel.style.width=w+'px';
  panel.style.top=(r.bottom+6)+'px';
  panel.style.left=Math.max(8,Math.min(r.right-w,window.innerWidth-w-8))+'px';
  postObj({cmd:'filesList',plane,meta:fpMeta(plane)||{}});
}
function fpRow(f,kind){
)HTML") + QString::fromUtf8(R"HTML(  const row=document.createElement('div');row.className='mprow frow';
  row.title=(f.path||f.rel||f.name||'')+'\n左键打开 · 右键在文件夹里显示';
  const ic=document.createElement('span');ic.className='mpico';
  ic.innerHTML=ATT_ICON;
  const wrap=document.createElement('span');wrap.className='mpname';
  const nm=document.createElement('b');nm.textContent=f.name||'';
  const dir=document.createElement('i');dir.className='fdir';
  dir.textContent=fpTime(f.mtime);
  wrap.append(nm,dir);
  const sz=document.createElement('span');sz.className='fsize';
  sz.textContent=fpFmt(f.size||0);
  row.append(ic,wrap,sz);
  const open=()=>{
    if(!f.path){fpFlash('这条没有本机路径，打不开');return;}
    postObj({cmd:'openFile',plane:FP.plane,path:f.path});
  };
  row.addEventListener('click',open);
  row.addEventListener('contextmenu',e=>{
    e.preventDefault();
    if(!f.path){fpFlash('这条没有本机路径');return;}
    postObj({cmd:'revealFile',plane:FP.plane,path:f.path});
  });
  return row;
}
function fpFlash(msg){FP.err=msg;fpRender(FP.data);}
function fpRender(j){
  FP.data=j;
  const panel=$('fpPanel');panel.innerHTML='';
  const head=document.createElement('div');head.className='fphead';
  const t=document.createElement('b');t.textContent='产物与文件';
  const cnt=document.createElement('span');cnt.className='fpcnt';
  const files=(j&&j.files)||[],arts=(j&&j.artifacts)||[];
  cnt.textContent=FP.err||
    ('产物 '+arts.length)+(files.length?(' · 文件 '+files.length):'');
  if(FP.err)cnt.style.color='var(--danger)';
  const x=document.createElement('button');x.className='fpx';x.textContent='×';
  x.setAttribute('aria-label','关闭');x.onclick=fpClose;
  head.append(t,cnt,x);panel.append(head);
  if(j&&j.error&&!j.op){
    const e=document.createElement('div');e.className='fempty';
    e.textContent=j.error;panel.append(e);return;
  }
  if(!arts.length&&!files.length){
    const e=document.createElement('div');e.className='fempty';
    e.textContent='这个会话的最近 24 小时没有产物，也没有传上来的文件。';
    panel.append(e);return;
  }
  if(arts.length){
    const sec=document.createElement('div');sec.className='mpsec';
    sec.textContent='产物 · 最近 24 小时（工作区）';panel.append(sec);
    arts.forEach(f=>panel.append(fpRow(f,'art')));
  }
  if(files.length){
    const sec=document.createElement('div');sec.className='mpsec';
    sec.textContent='传到/粘到电脑的（inbox）';panel.append(sec);
    files.forEach(f=>panel.append(fpRow(f,'file')));
  }
}
window.__setFilePanel=function(o){
  if(!o)return;
  if(o.op){  // openFile/revealFile 的失败回执：面板原位报一句，不另弹窗
    if(FP.open){FP.err=o.error||'操作失败';fpRender(FP.data);}
    return;
  }
  if(!FP.open||o.plane!==FP.plane)return;
  FP.err='';
  if(o.ok===false){fpRender({error:'定位不到这个会话的文件目录'});return;}
  fpRender(o);
};
$('dchatFiles').onclick=e=>fpOpen('dchat',e.currentTarget);
$('chatFiles').onclick=e=>fpOpen('chat',e.currentTarget);
document.addEventListener('mousedown',e=>{
  if(!FP.open)return;
  const panel=$('fpPanel');
  if(panel.contains(e.target)||e.target.closest('.fplink'))return;
  fpClose();
});
window.addEventListener('resize',()=>{if(FP.open)fpClose();});
// ---------- 粘贴图片（桌面端）----------
// 剪贴板里的图只有 blob、没有本机路径，所以走「页面读 blob → base64 →
// WebMessage → native 落进会话 inbox → 回推路径当附件」。和手机上传同一套
// 语义，只是不过 HTTP。纯文字粘贴不拦，照常进 textarea。
function pastePlane(){
  if(dchatOpen&&!$('dchat').hidden)return 'dchat';
  if(CHAT&&!$('chat').hidden)return 'chat';
  return '';
}
function pasteCtx(plane){
  if(plane==='dchat'&&DSCHAT)
    return {id:'',session:DSCHAT.row.id,
      project:DSCHAT.row.project||'',exe:DSCHAT.agent.exe};
  // 待办派发面：chatOpenedId 就是待办 id，native 按它反查项目/会话。
  if(plane==='chat'&&CHAT)
    return {id:chatOpenedId,session:'',project:'',exe:CHAT.agentExe||''};
  return null;
}
function blobB64(blob){
  return new Promise((res,rej)=>{
    const r=new FileReader();
    r.onload=()=>{
      const s=String(r.result||'');const i=s.indexOf(',');
      res(i<0?'':s.slice(i+1));
    };
    r.onerror=()=>rej(r.error||new Error('读取失败'));
    r.readAsDataURL(blob);
  });
}
document.addEventListener('paste',async e=>{
  const plane=pastePlane();if(!plane)return;
  const ctx=pasteCtx(plane);if(!ctx)return;
  const items=(e.clipboardData&&e.clipboardData.items)||[];
  const imgs=[];
  for(const it of items){
    if(it.kind==='file'&&/^image\//i.test(it.type)){
      const f=it.getAsFile();if(f)imgs.push(f);
    }
  }
  if(!imgs.length)return;  // 没有图片：放行，让文字正常粘进输入框
  e.preventDefault();
  cNotice(plane,'正在保存粘贴的图片…');
  for(let i=0;i<imgs.length;i++){
    const f=imgs[i];
    const ext=/jpe?g/i.test(f.type)?'jpg':'png';
    const name='粘贴图片'+(imgs.length>1?('-'+(i+1)):'')+'.'+ext;
    let data='';
    try{data=await blobB64(f);}catch(_){
      cNotice(plane,'粘贴失败：读不出剪贴板图片','bad');continue;
    }
    postObj({cmd:'savePaste',plane,name,data,
      id:ctx.id,session:ctx.session,project:ctx.project,exe:ctx.exe});
  }
});
function cGrow(prefix){
  const ta=$(prefix+'Text');if(!ta)return;
  ta.style.height='auto';
  ta.style.height=Math.min(ta.scrollHeight,132)+'px';
}
function cValue(prefix,v){
  const ta=$(prefix+'Text');if(!ta)return;
  ta.value=v;cGrow(prefix);cSync(prefix);draftTouch(prefix);
}
function cSync(prefix){
  const ta=$(prefix+'Text');if(!ta)return;
  cGrow(prefix);
  cNoticeDropOnEmpty(prefix);
  const n=ta.value.trim().length,cc=$(prefix+'Chars');
  cc.hidden=n===0;
  if(n){cc.textContent=String(n);
    cc.className='cchars'+(n>C_MAX?' over':(n>C_MAX*0.8?' warn':''));}
  // 派发未回执：按钮保持「派发中…」，别让清空后的 sync 把它解禁。
  const b=$(prefix+'Send');
  if(b&&b.dataset.busy==='1')return;
  // 宿主报「这一轮正在跑」且输入框空着：这颗键让位给「停止生成」。
  if(cRunning(prefix)&&n===0&&!attHas(prefix)){
    cStopReady(prefix,!ta.disabled,'停止生成');
    return;
  }
  // 只有附件没有正文也能发（正文由路径自动拼）。
  cSendReady(prefix,!ta.disabled&&(n>0||attHas(prefix)));
}
function cSendReady(prefix,on,sendLabel){
  const b=$(prefix+'Send');if(!b)return;
  b.dataset.busy='0';
  b.disabled=!on;
  if(b.classList)b.classList.remove('stopmode');
  b.dataset.label=sendLabel||b.dataset.label||'发送';
  // 按钮只留图标（用户 2026-11-18：别写「派发」两个字），文字给 title/aria。
  b.title=b.dataset.label;
  b.setAttribute('aria-label',b.dataset.label);
  b.innerHTML=C_PLANE_SVG;
}
// 运行中且输入框空着：这颗键就是「停止生成」（同 DSH 的停止键）。
function cStopReady(prefix,on,label){
  const b=$(prefix+'Send');if(!b)return;
  b.dataset.busy='0';
  b.disabled=!on;
  b.dataset.label=label;
  b.title=label;
  b.setAttribute('aria-label',label);
  if(b.classList)b.classList.add('stopmode');
  b.innerHTML=C_STOP_SVG;
}
function cBusy(prefix){
  const b=$(prefix+'Send');if(!b)return;
  b.dataset.busy='1';b.disabled=true;
  // 进行中换成旋转环宁不写字——宽度固定，切换不跳。
  b.innerHTML=C_SPIN_SVG;
}
// 解在途锁（只清标志，按钮状态交给下一次 cSync 按内容重算）。桌面两端都是
// 异步回执：dchat 由 __setDispatchResult 复位，chat 由在途收场/看门狗复位。
function cIdle(prefix){
  const b=$(prefix+'Send');if(b)b.dataset.busy='0';
}
function cNotice(prefix,text,kind){
  const bar=$(prefix+'Bar'),el=$(prefix+'Notice');
  el.textContent=text||'';
  el.className='cnotice'+(kind?' '+kind:'');
  bar.hidden=!text;
}
// notice 常驻判据：bad（拒绝原因，草稿可能已被别处重发顶掉）钉住到下一次
// 输入/回执；其余态在输入清空时收起，不占行。
function dchatNoticePin(){
  const el=$('dchatNotice');return!!el&&el.classList.contains('bad')
    &&!$('dchatBar').hidden;
}
function cNoticeDropOnEmpty(prefix){
  const bar=$(prefix+'Bar');
  if(bar&&!bar.hidden&&!$(prefix+'Notice').classList.contains('bad')
     &&!$(prefix+'Text').value.trim())bar.hidden=true;
}
// ---------- 聊天页：打开即最新，旧记录上翻按页加载 ----------
let CHAT=null,chatMsgs=[],chatIds=new Set(),chatTotal=0,chatHasMore=false,
    chatLoading=false,chatOpenedId='',chatAtBottom=true,chatLive=null,CHAT_ECHO='';
function msgKey(m){return m.id||(m.at+'|'+m.role+'|'+(m.text||'').slice(0,80));}
// 派发先上屏：不等回执，先把这条用户消息画进对话；真记录回来再替换 / 失败撤掉。
function chatEchoPush(text){
  const id='echo-'+Date.now()+'-'+Math.random().toString(36).slice(2);
  chatMsgs.push({id:id,role:'user',text:String(text||''),
    at:new Date().toISOString(),_echo:true});
  chatIds.add(id);CHAT_ECHO=id;
  paintChat('append');
  return id;
}
function chatEchoDrop(id){
  const i=chatMsgs.findIndex(m=>m.id===id);
  if(i<0)return;
  chatMsgs.splice(i,1);chatIds.delete(id);paintChat('append');
}
// 底部实时行：宿主长轮（OpenSquilla 一轮能跑 40 分钟）在 transcript 里没有新行，
// 页面只剩旧消息＝「半天没动静」（用户 2026-11-20 报）。native 把进行中那张
// 卡的最新活动回声（思考中/调用工具…）和本轮已跑时长塞进 live，这里原位改文字，
// 不重排版——每拍重画 50 条气泡会打断滚动和选中。两个聊天面（待办会话/派发会话）
// 共用这一份渲染。
function renderLiveRow(listId,live){
  const list=$(listId);if(!list)return;
  let el=list.querySelector('.bublive');
  if(!live||!live.text){if(el)el.remove();return;}
  const atBottom=list.scrollHeight-list.scrollTop-list.clientHeight<60;
  if(!el){
    el=document.createElement('div');el.className='bubsys bublive';
    const dot=document.createElement('span');dot.className='dot';
    const t=document.createElement('span');t.className='t';
    const bt=document.createElement('span');bt.className='bt';
    el.append(dot,t,bt);
  }
  el.querySelector('.t').textContent=live.text;
  el.querySelector('.bt').textContent=live.at?hhmm(live.at):'';
  if(list.lastElementChild!==el)list.append(el);
  if(atBottom)list.scrollTop=list.scrollHeight;
}
function renderLive(){renderLiveRow('chatList',chatLive);}
function renderDLive(){renderLiveRow('dchatList',dchatLive);}
// 手机传上来的附件在正文里是「请查看文件：<PC 绝对路径>」——那是给 agent 按
// 路径读文件用的，不该给人看（2026-11-18 用户：「我发的不是这个安全提示吗」，
// 他指的就是这行字）。渲染时摘掉，换成文件名条；桌面上悬停能看全路径。
// 两种行都摘：给 agent 的指令行（【附件】…）和路径行（请查看文件：…）。
const ATT_LINE_RE=/^(?:请查看文件：(.+)|【附件】.*)$/gm;
function splitAttLines(text){
  const files=[];
  const rest=(text||'').replace(ATT_LINE_RE,(m,p)=>{if(p&&p.trim())files.push(p.trim());return '';})
    .replace(/\n{3,}/g,'\n\n').trim();
  return {files:files,rest:rest};
}
function bubble(m){
  // 系统信息行（工具调用耗时 / 后台任务完成）：灰色一行，不是对话气泡。
  if(m.role==='system'){
    const s=document.createElement('div');s.className='bubsys';
    const tx=document.createElement('span');tx.className='t';tx.textContent=m.text||'';
    s.append(tx);
    if(m.at){const t=document.createElement('span');t.className='bt';
      t.textContent=hhmm(m.at);s.append(t);}
    return s;
  }
  const isUser=m.role==='user';
  let text=m.text||'', attFiles=[];
  if(isUser){const sp=splitAttLines(text);text=sp.rest;attFiles=sp.files;}
  const d=document.createElement('div');
  d.className='bub '+(isUser?'user':'assistant');
  const who=document.createElement('span');who.className='who';
  who.textContent=isUser?'我':'Agent';
  d.append(who);
  if(text){const body=document.createElement('span');body.textContent=text;d.append(body);}
  if(attFiles.length){
    const box=document.createElement('div');box.className='bubatts';
    attFiles.forEach(p=>{
      const name=p.split(/[\\/]/).pop()||'附件';
      const row=document.createElement('span');row.className='bubatt';
      row.title=p;                       // 悬停看完整路径，方便在电脑上定位
      const ic=document.createElement('span');ic.className='ic';
      ic.innerHTML=ATT_ICON;
      const nm=document.createElement('b');nm.textContent=name;
      row.append(ic,nm);
      box.append(row);
    });
    d.append(box);
  }
  if(m.at){const t=document.createElement('span');t.className='bt';
    t.textContent=hhmm(m.at);d.append(t);}
  return d;
}
// 内容没填满视口时没有滚动事件，上翻加载永远不会触发——自动续载旧页
// 直到填满或没有更旧（高窗口实测 bug）。
// B1：待答请求只读卡片（授权/提问）。内联应答是 B2/B3，这里先展示。
function requestCard(req){
  const d=document.createElement('div');d.className='reqcard';
  d.dataset.reqId=req.id||'';   // 失败回执按 id 找卡（见 applyAnswerFailure）
  const head=document.createElement('div');head.className='reqhead';
  if(req.kind==='approval'){
    head.textContent='🔐 等你授权'+(req.toolName?'：'+req.toolName:'');
    d.append(head);
    if(req.reason){const r=document.createElement('div');r.className='reqreason';
      r.textContent=req.reason;d.append(r);}
    if(req.answerable){
      // B3：可答授权——允许/拒绝两键，提交 outcome 走 answer 动作。
      const row=document.createElement('div');row.className='reqrow';
      const mk=(label,outcome,primary)=>{const b=document.createElement('button');
        b.className='btn reqbtn'+(primary?' primary':'');b.textContent=label;
        b.onclick=()=>{row.querySelectorAll('button').forEach(x=>x.disabled=true);
          b.textContent='已提交…';
          postObj({cmd:'answer',id:chatOpenedId,requestId:req.id,outcome:outcome});};
        return b;};
)HTML") + QString::fromUtf8(R"HTML(      row.append(mk('允许','allowed-once',true),mk('拒绝','rejected',false));
      d.append(row);
      // 回执行：提交失败时把原因写在卡上（原来只在页顶飘 notice，长记录里
)HTML") + QString::fromUtf8(R"HTML(      // 滚出去就看不见，用户 2026-11-16 反馈「点了没反应」）。
      const st=document.createElement('div');st.className='reqstate';st.hidden=true;
      d.append(st);d._reqState=st;
    }
  }else if(!req.answerable){
    head.textContent='❓ 等你选方案';d.append(head);
    (req.questions||[]).forEach(q=>{
      const qd=document.createElement('div');qd.className='reqq';
      const qt=document.createElement('div');qt.className='reqqt';
      qt.textContent=q.question||q.header||'';qd.append(qt);
      (q.options||[]).forEach(o=>{const od=document.createElement('div');
        od.className='reqopt';od.textContent='· '+o.label;qd.append(od);});
      d.append(qd);
    });
  }else{
    // B2：可答——每题一列按钮，点即选；「提交回答」经 handleWebAction 排队给插件。
    head.textContent='❓ 等你选方案';d.append(head);
    const sel={};const custom={};
    (req.questions||[]).forEach(q=>{
      const qd=document.createElement('div');qd.className='reqq';
)HTML") + QString::fromUtf8(R"HTML(      const qt=document.createElement('div');qt.className='reqqt';
      qt.textContent=q.question||q.header||'';qd.append(qt);
      sel[q.id]=new Set();
      (q.options||[]).forEach(o=>{
        const b=document.createElement('button');b.className='reqbtn';
        b.textContent=o.label;
        if(o.description){b.title=o.description;}
        b.onclick=()=>{
          if(q.multi_select){sel[q.id].has(o.label)?sel[q.id].delete(o.label):sel[q.id].add(o.label);}
          else{sel[q.id]=new Set([o.label]);custom[q.id]='';}
          syncSel();
        };
        qd.append(b);
      });
      const ci=document.createElement('input');ci.className='reqcustom';
      ci.type='text';ci.placeholder='或自己写一个回答…';
      ci.oninput=()=>{custom[q.id]=ci.value.trim();
        if(custom[q.id]){sel[q.id].clear();syncSel();}};
      qd.append(ci);
      const syncSel=()=>{
        const btns=qd.querySelectorAll('.reqbtn');
        (q.options||[]).forEach((o,i)=>{if(btns[i])btns[i].classList.toggle('on',sel[q.id].has(o.label));});
      };
      d.append(qd);
    });
    const send=document.createElement('button');send.className='btn primary reqsend';
    send.textContent='提交回答';
    send.onclick=()=>{
      const batch=(req.questions||[]).map(q=>({id:q.id,
        selected:[...(sel[q.id]||[])],
        ...(String(custom[q.id]||'')?{custom:String(custom[q.id])}:{}),
      }));
      if(batch.some(a=>!a.selected.length&&!a.custom)){
        stateEl.textContent='每个问题都要选一项或写一句';return;}
      send.disabled=true;send.textContent='已提交，等确认…';
      postObj({cmd:'answer',id:chatOpenedId,requestId:req.id,answers:batch});
    };
    const stateEl=document.createElement('div');stateEl.className='reqstate';
    d.append(send,stateEl);
  }
  const hint=document.createElement('div');hint.className='reqhint';
  hint.textContent=!req.answerable?'暂在宿主界面应答（内联应答未开启）'
    :(req.kind==='approval'?'允许/拒绝直接生效——等于替你在电脑上点了按钮'
    :'点选项后提交——等于替你在电脑 DSH 界面里点了按钮');
  d.append(hint);
  return d;
}
// 应答失败回执：把原因写进**对应那张卡**，并恢复按钮可用（能重试）。
// 卡片每次重绘都会重建，所以由 renderChatFrame 在每帧调用，按 id 找卡。
function applyAnswerFailure(){
  const d=STATE.dispatch||{};
  if(!d.noticeRequest||d.noticeId!==chatOpenedId) return;
  const card=[...document.querySelectorAll('.reqcard')]
    .find(c=>c.dataset.reqId===d.noticeRequest);
  if(!card) return;
  const st=card._reqState;
  if(st){st.hidden=false;st.textContent=d.notice||'提交失败，请重试';
    st.style.color='var(--danger)';}
  card.querySelectorAll('.reqbtn').forEach(b=>{b.disabled=false;});
}
function maybeAutoLoad(){  const list=$('chatList');
  if(chatHasMore&&!chatLoading&&chatOpenedId&&
     list.scrollHeight<=list.clientHeight+80){
    chatLoading=true;
    const ld=$('chatLoad');if(ld)ld.textContent='正在加载更早的记录…';
    postObj({cmd:'chatOlder',id:chatOpenedId,offset:chatMsgs.length});
  }
}
// mode: init＝首帧直接定位到最新（无滚动动画）；prepend＝上翻旧页保持视觉锚点；
// append＝新消息，在底部就跟随，不在底部就亮 pill 不打断读历史。
function paintChat(mode,prevH,prevTop){
  const list=$('chatList');
  list.replaceChildren();
  if(chatHasMore){
    const ld=document.createElement('div');ld.className='chatload';ld.id='chatLoad';
    ld.textContent=chatLoading?'正在加载更早的记录…':'上翻加载更早的记录';
    list.append(ld);
  }
  if(!chatMsgs.length){
    const e=document.createElement('div');e.className='chatempty';
    e.textContent=(CHAT&&CHAT.supported===false)
      ?(CHAT.error||'暂不支持聊天记录查看'):'这条会话还没有对话记录';
    list.append(e);
  }
  chatMsgs.forEach(m=>list.append(bubble(m)));
  ((CHAT&&CHAT.requests)||[]).forEach(req=>list.append(requestCard(req)));
  renderLive();
  if(mode==='init'){
    chatAtBottom=true;$('chatNew').hidden=true;
    // 打开即最新：同步定位 + 多帧兜底（WebView2 解除隐藏后布局可能晚落定，
    // 切换会话的边界场景实测会落空，setTimeout 重试兜住）。
    const pin=()=>{list.scrollTop=list.scrollHeight;};
    pin();
    requestAnimationFrame(pin);
    setTimeout(pin,60);setTimeout(pin,200);setTimeout(pin,500);
  }else if(mode==='prepend'){
    list.scrollTop=prevTop+(list.scrollHeight-prevH);
  }else{
    if(chatAtBottom){list.scrollTop=list.scrollHeight;$('chatNew').hidden=true;}
    else{$('chatNew').hidden=false;}
  }
  maybeAutoLoad();
}
function mergeChatPage(p,mode){
  chatTotal=p.total||0;
  chatLive=p.live||null;
  const msgs=p.messages||[];
  if(mode==='init'){
    chatMsgs=msgs.slice();chatIds=new Set(chatMsgs.map(msgKey));
    paintChat('init');
  }else{
    const fresh=msgs.filter(m=>!chatIds.has(msgKey(m)));
    if(fresh.length){
      // 服务端已有 user 回声 → 撤掉本地先上屏的占位；顺手解「派发中…」的锁
      // （成功派发不再有 notice，不能再靠 notice 文案变了解锁）。
      if(fresh.some(m=>m.role==='user'))chatMsgs=chatMsgs.filter(m=>!m._echo);
      fresh.forEach(m=>{chatIds.add(msgKey(m));chatMsgs.push(m);});
      paintChat('append');
      if(CHAT_PENDING&&fresh.some(m=>m.role==='user')){
        CHAT_PENDING='';CHAT_SENT_NOTICE='';attClear('chat');
        cSendReady('chat',!$('chatText').disabled
          &&($('chatText').value.trim().length>0||attHas('chat')));
      }
    }
  }
  // 本地算剩余：轮询推的是最新页，它的 hasMore 不代表已加载范围之外还有旧页。
  chatHasMore=chatMsgs.length<chatTotal;
  renderChatFrame();
  renderLive();  // 没有新消息也要刷：本轮已跑时长在走
}
function renderChatFrame(){
  if(!CHAT)return;
  $('chatTitle').textContent=CHAT.sessionTitle||CHAT.title||'会话';
  const st=$('chatStage');st.textContent=LABEL[CHAT.stage]||'';
  st.style.color=COLOR[CHAT.stage]||'var(--muted)';
  // 顶栏 meta 与派发页同款：Agent 名 · 项目名（dspHasProject 过滤临时工作区）。
  $('chatMeta').textContent=(CHAT.agentName||CHAT.agentExe||'')
    +(dspHasProject(CHAT.project)?' · '+dspProjectName(CHAT.project):'');
  mpSyncChip('chat');mpRenderPanel('chat');
  const d=STATE.dispatch||{};
  const notice=(d.noticeId===chatOpenedId)?(d.notice||''):'';
  // 派发在途的收场：Qt 处理完这一发（受理排队或守卫拒绝）后会推新状态，
  // notice/草稿任一变化即视为下文已到。草稿非空＝被拒（正文回填可改可重发）；
  // notice 文案变了＝受理或回执。两条路径都退出「派发中…」。
  if(CHAT_PENDING&&((d.notice||'')!==CHAT_SENT_NOTICE
                    ||d.draftId===chatOpenedId)){
    const rejected=d.draftId===chatOpenedId&&d.draftText;
    if(rejected){
      cValue('chat',d.draftText);
      // 被拒：撤掉先上屏的乐观气泡，正文回填到输入框。
      if(CHAT_ECHO){chatEchoDrop(CHAT_ECHO);CHAT_ECHO='';}
    }else{
      attClear('chat');  // 受理了：附件路径已随正文送出去
      CHAT_ECHO='';
    }
    CHAT_PENDING='';CHAT_SENT_NOTICE='';
    cSendReady('chat',!$('chatText').disabled
      &&($('chatText').value.trim().length>0||attHas('chat')));
  }
  cNotice('chat',notice,d.noticeKind||'');
  // 失败原因也落到那张卡上（页顶 notice 在长记录里容易被滚出视野）。
  applyAnswerFailure();
  // 重启按钮跟着 ZCode 派发通知走（对话区不热刷新，重启才能看到全文）。
  $('chatRestart').hidden=!(notice && d.noticeExe==='ZCode.exe');
  if(d.draftId===chatOpenedId&&d.draftText&&!$('chatText').value)
    cValue('chat',d.draftText);
  cLabel('chat',chatTotal?'发送':'发首条');
  cSync('chat');
  // 兜底：只要用户停在底部，每次状态推送都重新贴底——首帧定位若因布局
  // 晚落定而落空，这里最迟下一拍补上（高窗口/切换会话边界场景）。
  if(chatAtBottom){const l=$('chatList');
    if(l.scrollHeight>l.clientHeight)l.scrollTop=l.scrollHeight;}
  renderFoot();
}
// 上翻的旧页由 Qt 单独推来（chatOlder → pushChat），不进整份 state。
window.__setChatPage=function(p){
  if(!p||!p.id||p.id!==chatOpenedId)return;
  chatLoading=false;chatTotal=p.total||chatTotal;
  const fresh=(p.messages||[]).filter(m=>!chatIds.has(msgKey(m)));
  if(!fresh.length){const ld=$('chatLoad');
    if(ld)ld.textContent='上翻加载更早的记录';
    chatHasMore=chatMsgs.length<chatTotal;return;}
  const list=$('chatList');const prevH=list.scrollHeight,prevTop=list.scrollTop;
  fresh.forEach(m=>chatIds.add(msgKey(m)));
  chatMsgs=fresh.concat(chatMsgs);
  chatHasMore=chatMsgs.length<chatTotal;
  paintChat('prepend',prevH,prevTop);
};
function sendChat(){
  const exe=chatExe(),sid=chatSid();
  const typed=$('chatText').value.trim();
  const refs=attText('chat');
  const t=typed?(refs?typed+'\n'+refs:typed):refs;
  if(!sid)return;
  const running=liveIsRunning(exe,sid);
  // 运行中：空输入＝停止（同 DSH 的停止键），有正文＝插话（不另起一轮）。
  if(running&&!t){
    // 在途标记留着：按钮的解锁交给下面那套「notice 变了＝这一发有下文」的
    // 收场逻辑（cBusy 之后必须先有一次 cSendReady，否则会一直转圈）。
    CHAT_PENDING='__stop__';
    CHAT_SENT_NOTICE=((STATE.dispatch||{}).notice)||'';
    cBusy('chat');cNotice('chat','正在停止这一轮…');
    postObj({cmd:'control',action:'stop',exe:exe,session:sid});
    setTimeout(()=>{
      if(!CHAT_PENDING)return;
      CHAT_PENDING='';CHAT_SENT_NOTICE='';
      cSendReady('chat',!$('chatText').disabled
        &&($('chatText').value.trim().length>0||attHas('chat')));
    },5000);
    return;
  }
  if(!t)return;
  if(!liveIsOpen(exe,sid)){
    cNotice('chat','这条会话没在 '+((CHAT&&CHAT.agentName)||'宿主')
      +' 里打开——先在那边点开它再发','bad');
    return;
  }
  if(running){
    CHAT_PENDING=typed||t;
    CHAT_SENT_NOTICE=((STATE.dispatch||{}).notice)||'';
    cBusy('chat');cNotice('chat','正在插话（并进当前这一轮，不另起一轮）…');
    postObj({cmd:'control',action:'steer',exe:exe,session:sid,text:t});
    cValue('chat','');
    setTimeout(()=>{
      if(!CHAT_PENDING)return;
      CHAT_PENDING='';CHAT_SENT_NOTICE='';
      cSendReady('chat',!$('chatText').disabled
        &&($('chatText').value.trim().length>0||attHas('chat')));
    },5000);
    return;
  }
  const model=mpPicked('chat');
  // 在途正文记原文（不含路径行）：收场时拿它跟输入框对账。
  CHAT_PENDING=typed||t;
  CHAT_SENT_NOTICE=((STATE.dispatch||{}).notice)||'';
  cBusy('chat');
  cNotice('chat','');
  chatEchoPush(t);  // 先把消息画进对话，再等派发结果
  postObj({cmd:'dispatch',id:chatOpenedId,text:t,model:model||undefined});
  cValue('chat','');
  // 看门狗：postMessage 是单向的，连发同一会话时新 notice 与上一发同文案，
  // 在途判定不会触发，按钮会永久停在「派发中…」。5 秒兜底解一次锁。
  setTimeout(()=>{
    if(!CHAT_PENDING)return;
    CHAT_PENDING='';CHAT_SENT_NOTICE='';
    cSendReady('chat',!$('chatText').disabled
      &&($('chatText').value.trim().length>0||attHas('chat')));
  },5000);
  // 派发指令已接受：override 是一次性的，关面板并重置回「会话当前」。
  // 若被守卫拒绝，notice 会把原因写回本页（草稿留在 notice 提示里可复制）。
  mpReset('chat');mpSyncChip('chat');$('chatModelPanel').hidden=true;
}
// 派发在途正文：Qt 状态回流（notice/草稿）一到就退出在途态、恢复按钮。
// CHAT_SENT_NOTICE 记住发出那一刻的 notice 全文，文案一变即代表这一发有了下文
// （受理排队 / 守卫拒绝 / 回执落账后清空，三种都算收场）。
let CHAT_PENDING='',CHAT_SENT_NOTICE='';
function cLabel(prefix,label){
  const b=$(prefix+'Send');if(!b)return;
  if(b.dataset.busy==='1')return;  // 派发中不改文案
  b.dataset.label=label;
  // hint 跟按钮文案走（派发/发送/发首条三档），别写死两档——dchat 面复用
  // 这个函数时曾把「派发」显示成「发首条」。
  $(prefix+'Hint').textContent='Enter '+label+' · Shift+Enter 换行';
  cSendReady(prefix,!$(prefix+'Text').disabled
    &&($(prefix+'Text').value.trim().length>0||attHas(prefix)),label);
}
$('chatBack').onclick=()=>postObj({cmd:'chatBack'});
$('chatRefresh').onclick=()=>{
  if(!chatOpenedId)return;
  cNotice('chat','正在刷新记录…');
  chatMsgs=[];chatIds=new Set();chatTotal=0;chatHasMore=false;
  paintChat('init');
  postObj({cmd:'chatRefresh',id:chatOpenedId});
};
$('chatSend').onclick=sendChat;
$('chatAttach').onclick=()=>postObj({cmd:'pickFiles',plane:'chat'});
$('chatText').addEventListener('keydown',e=>{
  if(e.key==='Enter'&&!e.shiftKey&&!e.isComposing&&e.keyCode!==229){
    e.preventDefault();sendChat();}});
$('chatText').addEventListener('input',()=>{cSync('chat');draftTouch('chat');});
$('chatNew').onclick=()=>{const l=$('chatList');l.scrollTop=l.scrollHeight;
  chatAtBottom=true;$('chatNew').hidden=true;};
$('chatList').addEventListener('scroll',()=>{
  const list=$('chatList');
  chatAtBottom=list.scrollHeight-list.scrollTop-list.clientHeight<60;
  if(chatAtBottom)$('chatNew').hidden=true;
  if(list.scrollTop<80&&chatHasMore&&!chatLoading&&chatOpenedId){
    chatLoading=true;
    const ld=$('chatLoad');if(ld)ld.textContent='正在加载更早的记录…';
    postObj({cmd:'chatOlder',id:chatOpenedId,offset:chatMsgs.length});
  }
});
function adopt(s){
  STATE=s||{};
  WORK=STATE.work||{items:[]};
  WORKERS=STATE.workers||[];
  EVENTS=STATE.events||[];
  HEADER=STATE.header||{};
  LEFT=STATE.left||{};
  SYSTEM=STATE.system||{};
  KEYMAP=STATE.keymap||{};
  APPS=STATE.apps||{};
  GUIDE=STATE.guide||{};
  now=Date.now();
  applyTheme(STATE.theme||{});
  const c=(STATE.chat&&STATE.chat.id)?STATE.chat:null;
  if(c){
    // 先 render 把聊天页显示出来，再喂数据：隐藏元素 scrollHeight=0，
    // 「打开即最新」的定位会在不可见时落空（实测 bug）。
    if(chatOpenedId!==c.id){
      if(chatOpenedId)draftFlush('chat');  // 上一条待办会话的草稿先落盘
      chatOpenedId=c.id;selected=c.id;
      chatMsgs=[];chatIds=new Set();chatLoading=false;
      mpReset('chat');
      DRAFT_SUSPEND++;
      try{cValue('chat','');attClear('chat');}finally{DRAFT_SUSPEND--;}
)HTML") + QString::fromUtf8(R"HTML(      CHAT=c;render();mergeChatPage(c,'init');
      draftRestore('chat');  // 回到这条会话：上次没发出去的文本/附件放回来
    }else{
      CHAT=c;render();mergeChatPage(c,'append');
    }
  }else{
)HTML") + QString::fromUtf8(R"HTML(    if(chatOpenedId){
      draftFlush('chat');  // 退出待办会话：输入框文本/附件留作草稿
      chatOpenedId='';CHAT=null;chatMsgs=[];chatIds=new Set();chatLive=null;
      DRAFT_SUSPEND++;
      try{cValue('chat','');attClear('chat');}finally{DRAFT_SUSPEND--;}
      mpReset('chat');mpSyncChip('chat');}
    render();
  }
}
// ---------- 现代下拉菜单：接管原生 select 的展开层，value / change 事件保持不变 ----------
// 原 select 只加 .msel-native 视觉隐藏并移出 Tab 序，仍作为数据/事件源；
// 所有 replaceChildren / sel.value= 通过 MutationObserver + value setter 包装原位同步，
// 菜单开着时也不关闭、不重建已存在的条目节点（避免后台轮询把用户正要点的项换掉）。
const MSEL_SVG_CHEV='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="m6 9 6 6 6-6"/></svg>';
const MSEL_SVG_CHECK='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><path d="M4.5 12.5l5 5L19.5 6.5"/></svg>';
const mselRegistry=[];
let mselCurrent=null,mselPendingBacks=0;

function mselRenderMenu(m){
  const opts=Array.from(m.sel.options);
  const list=m.items||(m.items=[]);
  while(list.length>opts.length){list.pop().remove();}
  while(list.length<opts.length){
    const b=document.createElement('button');
    b.type='button';b.className='msel-item';b.setAttribute('role','option');
    b.tabIndex=-1;
    const t=document.createElement('span');t.className='itxt';
    const k=document.createElement('span');k.className='ick';k.setAttribute('aria-hidden','true');k.innerHTML=MSEL_SVG_CHECK;
    b.append(t,k);
    b.addEventListener('click',e=>{
      e.preventDefault();e.stopPropagation();
      mselChoose(m,Number(b.dataset.idx));
    });
    m.menu.append(b);list.push(b);
  }
  const selIdx=m.sel.selectedIndex;
  opts.forEach((o,i)=>{
    const b=list[i];
    b.dataset.idx=String(i);
    if(b.dataset.value!==o.value)b.dataset.value=o.value;
    b.title=o.textContent;
    const t=b.firstChild;
    if(t.textContent!==o.textContent)t.textContent=o.textContent;
    const on=i===selIdx;
    b.classList.toggle('sel',on);
    b.setAttribute('aria-selected',on?'true':'false');
    b.disabled=o.disabled;
  });
}

function mselSync(m){
  if(!m.sel.isConnected){if(mselCurrent===m)mselClose(m,false,true);return;}
  const opts=m.sel.options;
  const o=m.sel.selectedIndex>=0?opts[m.sel.selectedIndex]:null;
  const label=o?o.textContent:(opts.length?opts[0].textContent:'');
  if(m.label.textContent!==label)m.label.textContent=label;
)HTML") + QString::fromUtf8(R"HTML(  if(m.btn.disabled!==m.sel.disabled)m.btn.disabled=m.sel.disabled;
  if(mselCurrent===m){
    mselRenderMenu(m);
    if(!m.btn.getClientRects().length){m.pushed=false;mselCloseDom(m);return;}
    mselPlace(m);
  }
}
function mselSched(m){
  if(m.queued)return;
  m.queued=true;
  queueMicrotask(()=>{m.queued=false;mselSync(m);});
}

function mselPlace(m){
  const menu=m.menu, r=m.btn.getBoundingClientRect();
  menu.style.left='0px';menu.style.top='0px';
  menu.style.minWidth=r.width>148?Math.round(r.width)+'px':'';
  const mw=menu.offsetWidth, mh=menu.offsetHeight;
  const maxLeft=Math.max(8,window.innerWidth-mw-8);
  let left=Math.round(r.left);
  if(left>maxLeft)left=maxLeft;
  if(left<8)left=8;
  const below=window.innerHeight-r.bottom-8, above=r.top-8;
  const up=mh>below&&above>below;
  let top=up?Math.round(r.top-6-mh):Math.round(r.bottom+6);
  top=Math.max(8,Math.min(top,Math.max(8,window.innerHeight-mh-8)));
  menu.style.left=left+'px';menu.style.top=top+'px';
  menu.classList.toggle('msel-up',up);
}

function mselOpenMenu(m,focusMenu){
  if(m.sel.disabled||!m.btn.getClientRects().length)return;
  if(mselCurrent===m){mselClose(m,false,false);return;}
  if(mselCurrent)mselClose(mselCurrent,false,false);
  mselCurrent=m;
  m.wrap.classList.add('open');
  m.btn.setAttribute('aria-expanded','true');
  m.menu.hidden=false;
  mselRenderMenu(m);
  mselPlace(m);
  document.addEventListener('pointerdown',mselOnDocPointer,true);
  document.addEventListener('focusin',mselOnFocusIn,true);
  document.addEventListener('keydown',mselOnKeyDown,true);
  window.addEventListener('resize',mselOnViewport,false);
  window.addEventListener('blur',mselOnWindowBlur,false);
  window.addEventListener('scroll',mselOnScroll,true);
  m.historyWaiting=false;
  if(m.historyBack){
    if(mselPendingBacks>0)m.historyWaiting=true;
    else mselDoPush(m);
  }
  if(focusMenu){
    const all=m.items||[];
    const cur=all[m.sel.selectedIndex];
    if(cur&&!cur.disabled)cur.focus({preventScroll:true});
    else mselStepFocus(m,1);
  }
}

function mselCloseDom(m){
  if(mselCurrent!==m)return;
  mselCurrent=null;
  m.wrap.classList.remove('open');
  m.btn.setAttribute('aria-expanded','false');
  m.menu.hidden=true;
  m.menu.classList.remove('msel-up');
  m.historyWaiting=false;
  document.removeEventListener('pointerdown',mselOnDocPointer,true);
  document.removeEventListener('focusin',mselOnFocusIn,true);
  document.removeEventListener('keydown',mselOnKeyDown,true);
  window.removeEventListener('resize',mselOnViewport,false);
  window.removeEventListener('blur',mselOnWindowBlur,false);
  window.removeEventListener('scroll',mselOnScroll,true);
}
function mselClose(m,focusBtn,fromHistory){
  if(!m||mselCurrent!==m)return;
  mselCloseDom(m);
  const needBack=m.pushed&&!fromHistory;
  m.pushed=false;
  if(focusBtn)try{m.btn.focus({preventScroll:true});}catch(_){}
  if(needBack){
    try{
      if(history.state&&history.state.v==='msel-menu'){mselPendingBacks++;history.back();}
    }catch(_){}
  }
}
function mselChoose(m,i){
  const o=m.sel.options[i];
  if(!o||o.disabled)return;
  const prev=m.sel.value;
  m.sel.selectedIndex=i;
  mselSync(m);
  mselClose(m,true,false);
  if(m.sel.value!==prev)m.sel.dispatchEvent(new Event('change',{bubbles:true}));
}

function mselOnDocPointer(e){
  if(!mselCurrent)return;
  const m=mselCurrent;
  if(m.menu.contains(e.target)||m.wrap.contains(e.target))return;
  mselClose(m,false,false);
}
function mselOnFocusIn(e){
  if(!mselCurrent)return;
  const m=mselCurrent;
  if(m.menu.contains(e.target)||m.wrap.contains(e.target))return;
  mselClose(m,false,false);
}
function mselOnViewport(){if(mselCurrent)mselClose(mselCurrent,false,false);}
function mselOnWindowBlur(e){if(e.target===window)mselOnViewport();}
function mselOnScroll(e){
  if(!mselCurrent)return;
  if(mselCurrent.menu.contains(e.target))return;
  mselClose(mselCurrent,false,false);
}
function mselStepFocus(m,dir){
  const all=m.items||[];
  if(!all.length)return;
  let i=all.indexOf(document.activeElement);
  for(let n=0;n<all.length;n++){
    i=i<0?(dir>0?0:all.length-1):(i+dir+all.length)%all.length;
    if(!all[i].disabled){all[i].focus({preventScroll:true});return;}
  }
}
function mselFocusEdge(m,last){
  const all=m.items||[];
  for(let n=0;n<all.length;n++){
    const b=last?all[all.length-1-n]:all[n];
    if(b&&!b.disabled){b.focus({preventScroll:true});return;}
  }
}
function mselTabFrom(m,backwards){
  const sel='a[href],button:not(:disabled),input:not(:disabled),[tabindex]:not([tabindex="-1"])';
  const els=Array.from(document.querySelectorAll(sel))
    .filter(el=>!el.closest('.msel-menu')&&el.getClientRects().length);
  const i=els.indexOf(m.btn);
  if(i<0){m.btn.focus({preventScroll:true});return;}
  const j=i+(backwards?-1:1);
  if(j>=0&&j<els.length)els[j].focus({preventScroll:true});
}
function mselOnKeyDown(e){
  const m=mselCurrent;
  if(!m)return;
  if(e.key==='Escape'){
    e.preventDefault();e.stopPropagation();
    mselClose(m,true,false);return;
  }
  if(e.key==='Tab'){
    e.preventDefault();
    const back=e.shiftKey;
    mselClose(m,false,false);
    mselTabFrom(m,back);return;
  }
  if(e.key==='ArrowDown'){e.preventDefault();mselStepFocus(m,1);return;}
  if(e.key==='ArrowUp'){e.preventDefault();mselStepFocus(m,-1);return;}
  if(e.key==='Home'){e.preventDefault();mselFocusEdge(m,false);return;}
  if(e.key==='End'){e.preventDefault();mselFocusEdge(m,true);return;}
  if(e.key.length===1&&!e.ctrlKey&&!e.metaKey&&!e.altKey){
    const now=Date.now();
    m.typeBuf=(now-(m.typeAt||0)<600?(m.typeBuf||''):'')+e.key.toLowerCase();
    m.typeAt=now;
    const all=m.items||[];
    const start=all.indexOf(document.activeElement);
    for(let n=1;n<=all.length;n++){
      const idx=(start+n)%all.length;
      const b=all[idx];
      if(!b.disabled&&b.textContent.trim().toLowerCase().startsWith(m.typeBuf)){
        b.focus({preventScroll:true});break;
      }
    }
  }
}

function mselDoPush(m){
  if(mselCurrent!==m){m.historyWaiting=false;return;}
  m.historyWaiting=false;m.pushed=false;
  try{
    if(history.state&&history.state.v==='msel-menu'){m.pushed=true;}
    else{history.pushState({v:'msel-menu'},'');m.pushed=true;}
  }catch(_){m.pushed=false;}
}
function enhanceMsel(sel,historyBack){
  if(sel.dataset.mselReady==='1'||sel.multiple||sel.size>1)return null;
  sel.dataset.mselReady='1';
  sel.classList.add('msel-native');
  sel.tabIndex=-1;
  const wrap=document.createElement('div');
  wrap.className='msel';
  if(sel.id)wrap.dataset.for=sel.id;
  if(sel.style.flex)wrap.style.flex=sel.style.flex;
  const btn=document.createElement('button');
  btn.type='button';btn.className='msel-btn';
  if(sel.id)btn.id=sel.id+'Btn';
  const label=document.createElement('span');label.className='msel-txt';
  const chev=document.createElement('span');chev.className='msel-chev';
  chev.setAttribute('aria-hidden','true');chev.innerHTML=MSEL_SVG_CHEV;
  btn.append(label,chev);
  btn.title=sel.title||'';
  btn.setAttribute('aria-haspopup','listbox');
  btn.setAttribute('aria-expanded','false');
  if(sel.getAttribute('aria-label'))btn.setAttribute('aria-label',sel.getAttribute('aria-label'));
  const menu=document.createElement('div');
  menu.className='msel-menu';menu.setAttribute('role','listbox');menu.hidden=true;
  if(sel.id){menu.id=sel.id+'Menu';btn.setAttribute('aria-controls',menu.id);}
  if(sel.getAttribute('aria-label'))menu.setAttribute('aria-label',sel.getAttribute('aria-label'));

  sel.parentNode.insertBefore(wrap,sel);
  wrap.append(sel,btn);
  document.body.append(menu);

  const m={sel,wrap,btn,label,menu,historyBack:!!historyBack,pushed:false,items:null,queued:false};
  const sched=()=>mselSched(m);
  const vDesc=Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype,'value');
  if(vDesc&&vDesc.set){
    Object.defineProperty(sel,'value',{
      configurable:true,enumerable:vDesc.enumerable,
      get(){return vDesc.get.call(this);},
      set(v){vDesc.set.call(this,v);sched();}
    });
  }
  const iDesc=Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype,'selectedIndex');
  if(iDesc&&iDesc.set){
    Object.defineProperty(sel,'selectedIndex',{
      configurable:true,enumerable:iDesc.enumerable,
      get(){return iDesc.get.call(this);},
      set(v){iDesc.set.call(this,v);sched();}
    });
  }
  if(typeof MutationObserver!=='undefined'){
    new MutationObserver(sched).observe(sel,{childList:true,subtree:true,characterData:true,
      attributes:true,attributeFilter:['disabled','label','value']});
  }
  btn.addEventListener('click',e=>{
    e.preventDefault();e.stopPropagation();
    if(mselCurrent===m)mselClose(m,false,false);
    else mselOpenMenu(m,false);
  });
  btn.addEventListener('keydown',e=>{
    if(e.key==='ArrowDown'||e.key==='ArrowUp'){
      e.preventDefault();
      if(mselCurrent!==m)mselOpenMenu(m,true);
      else mselStepFocus(m,e.key==='ArrowDown'?1:-1);
    }else if(e.key==='Enter'||e.key===' '){
      e.preventDefault();mselOpenMenu(m,true);
    }
  });
  mselRegistry.push(m);
  mselSync(m);
  return m;
}

function initModernSelects(opts){
  const hb=!!(opts&&opts.historyBack);
  document.querySelectorAll('select').forEach(s=>enhanceMsel(s,hb));
  if(hb){
    window.addEventListener('popstate',()=>{
      if(mselPendingBacks>0)mselPendingBacks--;
      const m=mselCurrent;
      if(m&&m.historyWaiting&&mselPendingBacks===0){mselDoPush(m);return;}
      if(m&&m.pushed){m.pushed=false;mselCloseDom(m);}
    });
  }
}
window.mselSyncAll=function(){mselRegistry.forEach(mselSync);};

window.__setState=adopt;
window.__setTheme=applyTheme;
initModernSelects({historyBack:false});
adopt(STATE);
</script></body></html>)HTML");
}
