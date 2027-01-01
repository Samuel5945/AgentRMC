// LanWebServer 自测（移动端 M1）：配对/鉴权/白名单/路径越界/吊销/防爆破/开关。
// 顺带锁死 AgentBridge 必须回环——暴露到局域网的只能是 LanWebServer。
// 全部走本机临时端口（start(0)），不碰真实 45915/45916。
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <cstdio>
#include <functional>
#include <memory>

#include "core/AgentBridge.h"
#include "core/LanWebServer.h"

namespace {

bool ok = true;
int checks = 0;

void check(bool cond, const char *what, const QByteArray &context = QByteArray()) {
    ++checks;
    if (!cond) {
        std::fprintf(stderr, "FAIL %s ctx=%s\n", what, context.constData());
        ok = false;
    }
}

// 发一个请求，收全响应（服务端 Connection: close，以断开为收齐信号）再校验。
void request(QCoreApplication &app, quint16 port, const QByteArray &raw,
             const std::function<void(const QByteArray &)> &onResponse,
             const std::function<void()> &next) {
    auto *socket = new QTcpSocket(&app);
    auto *buf = new QByteArray();
    QObject::connect(socket, &QTcpSocket::connected, socket,
                     [socket, raw] { socket->write(raw); });
    QObject::connect(socket, &QTcpSocket::readyRead, socket,
                     [socket, buf] { buf->append(socket->readAll()); });
    QObject::connect(socket, &QTcpSocket::disconnected, socket,
                     [socket, buf, onResponse, next] {
                         onResponse(*buf);
                         delete buf;
                         socket->deleteLater();
                         next();
                     });
    socket->connectToHost(QHostAddress::LocalHost, port);
}

QByteArray post(const QByteArray &path, const QByteArray &body,
                const QByteArray &extraHeaders = QByteArray()) {
    return "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
           extraHeaders + "Content-Length: " + QByteArray::number(body.size()) +
           "\r\n\r\n" + body;
}

QByteArray get(const QByteArray &path, const QByteArray &extraHeaders = QByteArray()) {
    return "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + extraHeaders +
           "\r\n";
}

// 下载前的探活请求：页面用 HEAD 先问「这文件还在吗」。
QByteArray head(const QByteArray &path, const QByteArray &extraHeaders = QByteArray()) {
    return "HEAD " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + extraHeaders +
           "\r\n";
}

QByteArray cookieHeader(const QByteArray &token) {
    return "Cookie: armc_dev=" + token + "\r\n";
}

QByteArray csrf() { return "X-Requested-With: fetch\r\n"; }

// 从响应里抠出 Set-Cookie 的令牌。
QByteArray tokenFromResponse(const QByteArray &resp) {
    const int at = resp.indexOf("Set-Cookie: armc_dev=");
    if (at < 0) {
        return QByteArray();
    }
    const int start = at + QByteArray("Set-Cookie: armc_dev=").size();
    const int end = resp.indexOf(';', start);
    return resp.mid(start, end - start);
}

// 顺序执行器：一步验完再走下一步，避免 bridge_test 那种嵌套金字塔。
class Seq {
public:
    using Step = std::function<void(std::function<void()>)>;
    void add(Step step) { steps_.append(std::move(step)); }
    void start(std::function<void()> done) {
        done_ = std::move(done);
        run(0);
    }

private:
    void run(int i) {
        if (i >= steps_.size()) {
            done_();
            return;
        }
        steps_.at(i)([this, i] { run(i + 1); });
    }
    QList<Step> steps_;
    std::function<void()> done_;
};

}  // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    QTemporaryDir temp;
    if (!temp.isValid()) {
        std::fprintf(stderr, "FAIL: 临时目录建不出来\n");
        return 1;
    }
    // 主题根里放一张「图」，根外放一个秘密文件：越界请求必须拿不到。
    const QString themeRoot = temp.filePath("themes");
    QDir().mkpath(themeRoot);
    {
        QFile png(QDir(themeRoot).filePath("ok.png"));
        png.open(QIODevice::WriteOnly);
        png.write("PNGTESTBYTES");
        QFile secret(temp.filePath("secret.txt"));
        secret.open(QIODevice::WriteOnly);
        secret.write("TOPSECRET");
    }

    LanWebServer lan;
    check(LanWebServer::isAllowedAction("setScheme") &&
              !LanWebServer::isAllowedAction("sysUpgrade"),
          "setScheme in mobile action whitelist");
    lan.setThemeRoot(themeRoot);
    // 手机应用页图标：按 id 回 PNG；带冒号的自定义 id 要走 percent 解码。
    lan.setAppIconProvider([](const QString &id) {
        if (id == QStringLiteral("chrome")) {
            return QByteArrayLiteral("\x89PNG\r\n\x1a\nCHROMEICON");
        }
        if (id == QStringLiteral("custom:demo")) {
            return QByteArrayLiteral("\x89PNG\r\n\x1a\nCUSTOMICON");
        }
        return QByteArray();
    });
    lan.setAgentIconProvider([](const QString &agent) {
        if (agent == QStringLiteral("Qoder.exe")) {
            return QByteArrayLiteral("\x89PNG\r\n\x1a\nQODERAVATAR");
        }
        if (agent == QStringLiteral("自定义 Agent")) {
            return QByteArrayLiteral("\x89PNG\r\n\x1a\nCNAGENTICON");
        }
        return QByteArray();
    });
    QString providerState = QStringLiteral(
        R"({"work":{"items":[]},"meta":{"version":"test"}})");
    lan.setStateProvider([&] { return providerState; });
    QString lastCmd;
    QJsonObject lastAction;
    int actionCalls = 0;
    // 模拟主窗派发里等宿主冷启动的嵌套事件循环（2026-12-26 的 HTTP 0）。
    int slowActionMs = 0;
    lan.setActionHandler([&](const QJsonObject &action) {
        if (slowActionMs > 0) {
            const int waitMs = slowActionMs;
            slowActionMs = 0;
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < waitMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            }
        }
        lastCmd = action.value(QStringLiteral("cmd")).toString();
        lastAction = action;
        ++actionCalls;
        if (lastCmd == QStringLiteral("appAdd") &&
            action.value(QStringLiteral("name")).toString().trimmed().isEmpty()) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("code"), 400},
                               {QStringLiteral("cmd"), lastCmd},
                               {QStringLiteral("error"),
                                QStringLiteral("名称和路径都要填。")}};
        }
        if (lastCmd == QStringLiteral("appSources")) {
            return QJsonObject{
                {QStringLiteral("ok"), true},
                {QStringLiteral("code"), 200},
                {QStringLiteral("cmd"), lastCmd},
                {QStringLiteral("source"),
                 action.value(QStringLiteral("source")).toString()},
                {QStringLiteral("items"),
                 QJsonArray{QJsonObject{
                     {QStringLiteral("name"), QStringLiteral("TestApp")},
                     {QStringLiteral("path"),
                      QStringLiteral("C:\\Test\\TestApp.lnk")},
                     {QStringLiteral("folder"),
                      QStringLiteral("工具")}}}}};
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("code"), 200},
                           {QStringLiteral("cmd"), lastCmd}};
    });
    QString lastTranscriptId;
    int lastOffset = -1;
    lan.setTranscriptProvider([&](const QString &id, int offset, int limit) {
        lastTranscriptId = id;
        lastOffset = offset;
        if (id == QStringLiteral("item-1")) {
            return QStringLiteral(
                R"({"id":"item-1","supported":true,"messages":[],"total":0})");
        }
        return QString();  // 未知待办 → 404
    });
    lan.setSessionListProvider([] {
        return QStringLiteral(
            R"({"agents":[{"exe":"WorkBuddy.exe","name":"WorkBuddy","alive":true,"window":true,"can_dispatch":true,"count":1,"sessions":[{"id":"sess-1","title":"会话目录测试","project":"D:\\repo","updated_at":"2026-11-16T03:00:00.000Z","can_dispatch":true}]}]})");
    });
    QString lastSessionExe, lastSessionId;
    int lastSessionOffset = -1;
    lan.setSessionTranscriptProvider(
        [&](const QString &exe, const QString &session, int offset, int limit) {
            lastSessionExe = exe;
            lastSessionId = session;
            lastSessionOffset = offset;
            if (session == QStringLiteral("sess-1")) {
                return QStringLiteral(
                    R"({"sessionId":"sess-1","agentExe":"WorkBuddy.exe","supported":true,"messages":[],"total":0})");
            }
            return QString();  // 未知会话 → 404
        });
    QString upId, upName, upSession, upProject;
    QByteArray upData;
    lan.setUploadHandler([&](const QJsonObject &meta, const QByteArray &data) {
        upId = meta.value(QStringLiteral("id")).toString();
        upName = meta.value(QStringLiteral("filename")).toString();
        upSession = meta.value(QStringLiteral("session")).toString();
        upProject = meta.value(QStringLiteral("project")).toString();
        upData = data;
        // 两种定位都算合法：待办 id，或 session+project（从派发页直接进会话）。
        const bool byId = upId == QStringLiteral("item-1");
        const bool bySession =
            upSession == QStringLiteral("sess-9") &&
            upProject == QStringLiteral("D:/work/demo");
        if (!byId && !bySession) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("code"), 404}};
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("code"), 200},
                           {QStringLiteral("path"),
                            QStringLiteral("/inbox/") + upName}};
    });
    // 电脑文件（inbox）：列表与下载。下载侧只认 a.txt，其余一律 ok=false。
    QString lastInboxSession, lastInboxProject, lastInboxName;
    QString lastInboxScope, lastInboxAbs;
    lan.setInboxListProvider([&](const QJsonObject &meta) {
        lastInboxSession = meta.value(QStringLiteral("session")).toString();
        lastInboxProject = meta.value(QStringLiteral("project")).toString();
        return QString::fromUtf8(
            R"({"ok":true,"files":[{"name":"a.txt","size":5},{"name":"图.png","size":7}]})");
    });
    // 磁盘文件：流式下载（filePath）路径要一个真文件。内容按字节造，Range
    // 断言能按偏移验。名字 big.bin。
    const QString bigPath = temp.filePath("big.bin");
    QByteArray bigBytes;
    bigBytes.reserve(3 * 1024 * 1024 + 123);
    for (int i = 0; i < 3 * 1024 * 1024 + 123; ++i) {
        bigBytes.append(static_cast<char>(i & 0xFF));
    }
    {
        QFile f(bigPath);
        f.open(QIODevice::WriteOnly);
        f.write(bigBytes);
    }
    // HEAD 不能读文件内容：用一个「只要被打开读就算失败」的路径标记来验。
    // 做法是让 provider 只返回 filePath（不带 data），HEAD 走 serveDownload
    // 的 headOnly 分支——它只 open 取 size，不 read。这里统计 provider 返回的
    // data 是否为空，再断言 HEAD 的 Content-Length 正确。
    lan.setInboxFileProvider([&](const QJsonObject &meta) {
        const QString name = meta.value(QStringLiteral("name")).toString();
        lastInboxName = name;
        lastInboxScope = meta.value(QStringLiteral("scope")).toString();
        lastInboxAbs = meta.value(QStringLiteral("abs")).toString();
        LanWebServer::Download out;
        // 项目外绝对路径（scope=abs）：文件名/类型由服务端按真实文件给。
        if (lastInboxScope == QStringLiteral("abs")) {
            out.ok = true;
            out.name = QStringLiteral("LiquidDesk-1.4.7-B站封面-4x3.jpg");
            out.contentType = QByteArray("image/jpeg");
            out.data = QByteArray("JPGDATA");
            return out;
        }
        if (name == QStringLiteral("big.bin")) {
            out.ok = true;
            out.name = name;
            out.contentType = QByteArray("application/octet-stream");
            out.filePath = bigPath;
            out.size = bigBytes.size();
            return out;
        }
        // zipWrap 流式包壳：.exe 在明文 HTTP 下被 Chrome 拦，服务端拼 store zip。
        if (name == QStringLiteral("tool.exe")) {
            out.ok = true;
            out.name = QStringLiteral("tool.exe.zip");
            out.contentType = QByteArray("application/zip");
            out.filePath = bigPath;
            out.size = bigBytes.size();
            out.zipWrap = true;
            out.zipInnerName = QStringLiteral("tool.exe");
            out.zipCrc = 0;  // 测试不校验 CRC 值，只校验结构
            return out;
        }
        // 文件在、但类型不许下（主窗的 lanInboxFile 对这类回 error=file_refused）：
        // 模拟无后缀的文本产物——扩展名白名单与文件头都认不出。
        if (name == QStringLiteral("refused.bin")) {
            out.error = QStringLiteral("file_refused");
            return out;
        }
        if (name != QStringLiteral("a.txt")) {
            return out;  // ok=false → 404
        }
        out.ok = true;
        out.name = name;
        out.contentType = QByteArray("text/plain");
        out.data = QByteArray("HELLO");
        return out;
    });
    // 失效链接兜底（/m/file/resolve）：只演示「文件在、但类型不许下」这一种
    // 结果——原因码必须与 /m/file 同一套带回页面。
    lan.setInboxFileResolveProvider([&](const QJsonObject &meta) {
        LanWebServer::Download out;
        if (meta.value(QStringLiteral("abs")).toString().endsWith(
                QStringLiteral("refused.bin"))) {
            out.error = QStringLiteral("file_refused");
        }
        return out;
    });
    QJsonArray persisted;
    int persistCalls = 0;
    QObject::connect(&lan, &LanWebServer::devicesChanged,
                     [&](const QJsonArray &devices) {
                         persisted = devices;
                         ++persistCalls;
                     });

    if (!lan.start(0)) {
        std::fprintf(stderr, "FAIL: LAN 服务没监听起来\n");
        return 1;
    }
    const quint16 port = lan.port();
    check(port > 0, "auto port");

    // 桥必须仍是回环：无鉴权 IPC 暴露到局域网就是裸奔。
    AgentBridge bridge;
    check(bridge.start(0), "bridge start");
    check(bridge.serverAddress() == QHostAddress(QHostAddress::LocalHost),
          "bridge must stay loopback");

    QTimer::singleShot(30000, &app, [] {
        std::fprintf(stderr, "FAIL: 超时\n");
        QCoreApplication::exit(1);
    });

    QByteArray token;       // 配对成功后拿到的设备令牌
    QByteArray retiredToken;  // 重复配对前的旧令牌，轮换后必须失效
    QByteArray secondToken;
    QString deviceId;
    QString secondDeviceId;
    QString firstPairedAt;
    QString otherDeviceId;
    QString dupFirstId;
    QString dupSecondId;
    QByteArray pairingCode;

    Seq seq;
    const auto ask = [&](const QByteArray &raw,
                         const std::function<void(const QByteArray &)> &verify) {
        return [&, raw, verify](std::function<void()> next) {
            request(app, port, raw, verify, next);
        };
    };

    // 1. 静态页免鉴权。
    seq.add(ask(get("/m/"), [](const QByteArray &resp) {
        check(resp.startsWith("HTTP/1.1 200"), "GET /m/ 200", resp);
        check(resp.contains("text/html"), "GET /m/ html", resp);
        check(resp.contains("Cache-Control: no-store"), "GET /m/ no stale cache",
              resp);
        check(resp.contains("配对"), "GET /m/ has pair screen", resp);
        // 待办卡的骨架：手势提示层、勾选圈、批量条、底部提示。改版式时别把这几块弄丢。
        check(resp.contains("hint l"), "GET /m/ swipe hint", resp);
        check(resp.contains("chk.className"), "GET /m/ multi checkbox", resp);
        check(resp.contains("id=\"batchAll\""), "GET /m/ batch select-all", resp);
        check(resp.contains("id=\"toast\""), "GET /m/ toast", resp);
        check(resp.contains("id=\"workHint\""), "GET /m/ gesture guide", resp);
        check(resp.contains("id=\"workHintText\""), "GET /m/ gesture guide text", resp);
        check(resp.contains("id=\"pdispatch\""), "GET /m/ dispatch page", resp);
        check(resp.contains("选会话派任务"), "GET /m/ dispatch heading", resp);
        check(resp.contains("function projectGroup"), "GET /m/ group collapse",
              resp);
        // 没有项目的单任务统一收进「未分类任务」，不再按日期/目录名分组。
        check(resp.contains("未分类任务"), "GET /m/ unclassified section", resp);
        check(!resp.contains(">事件流</button>"), "GET /m/ events tab removed",
              resp);
        // 手机第三个页签是应用页：图标 + 应用名。标题/说明/状态文案/底部
        // 汇总与开关都只在电脑端有意义，手机端一概不画（用户 2026-11-25 定）。
        check(resp.contains("data-tab=\"2\"") && resp.contains(">应用</span>"),
              "GET /m/ third tab is apps", resp);
        // 底部导航按钮化：图标 + 文字 + 独立按钮块，带 aria-current 当前页语义。
        check(resp.contains("<nav id=\"tabbar\""), "GET /m/ tabbar is nav landmark", resp);
        check(resp.contains("class=\"tlab\""), "GET /m/ tabbar label span", resp);
        check(resp.contains("id=\"tabCount\""), "GET /m/ tabbar attention badge", resp);
        check(resp.contains("aria-current=\"page\""), "GET /m/ tabbar aria-current", resp);
        // 待我处理筛选/排序控件与「查看全部」复位入口。
        check(resp.contains("id=\"stageRow\""), "GET /m/ stage filter row", resp);
        check(resp.contains("id=\"workSort\""), "GET /m/ work sort select", resp);
        check(resp.contains("id=\"emptyReset\""), "GET /m/ empty reset button", resp);
        check(resp.contains("function renderStageBar"),
              "GET /m/ stage bar renderer", resp);
        check(resp.contains("id=\"papps\""), "GET /m/ apps page container", resp);
        check(resp.contains("id=\"appsBody\""), "GET /m/ apps body", resp);
        check(resp.contains("function renderApps"), "GET /m/ apps renderer",
              resp);
        check(resp.contains("cmd:'appOpen'"), "GET /m/ apps launch wiring", resp);
        // 图标下方要带应用名（只留图标会认不出谁是谁）。
        check(resp.contains("aname"), "GET /m/ app card keeps the name", resp);
        // 应用页可编辑：工具条 + 添加/移除弹层 + 开始菜单/桌面两个默认来源 +
        // 与桌面外壳同一套 app* 动作（走 /m/action 白名单，不弹 Qt 对话框）。
        check(resp.contains("id=\"appsAdd\""), "GET /m/ apps add button", resp);
        check(resp.contains("id=\"appsRestore\""), "GET /m/ apps restore button", resp);
        check(resp.contains("id=\"appsRescan\""), "GET /m/ apps rescan button", resp);
        // 应用页编辑模式：普通态不出现删除元素，点头部「编辑」后才渲染 × 且点卡不启动。
        check(resp.contains("id=\"appsEdit\""), "GET /m/ apps edit toggle", resp);
        check(resp.contains("APPS_EDITING"), "GET /m/ apps edit mode state", resp);
        check(resp.contains("function apToggleEdit"), "GET /m/ apps edit toggle handler", resp);
        check(resp.contains("if(APPS_EDITING)"), "GET /m/ delete only in edit mode", resp);
        check(resp.contains("abadge"), "GET /m/ app card status badge", resp);
        // 应用页改成桌面式四列网格（图标底板 + 名字），列数交给 CSS Grid，
        // 不再用按条目数现算列数的 CSS columns 瀑布流。
        check(resp.contains("grid-template-columns:repeat(4,minmax(0,1fr))"),
              "GET /m/ apps four-column grid", resp);
        check(resp.contains("class=\"apgroup\""),
              "GET /m/ apps toolbar grouped capsule", resp);
        check(!resp.contains("apAppsColumns"),
              "GET /m/ apps no JS column-count helper", resp);
        // 头部图标化：四个动作有 aria-label/tooltip + inline SVG，无文字按钮。
        check(resp.contains("aria-label=\"添加应用\"") &&
                  resp.contains("aria-label=\"编辑应用\"") &&
                  resp.contains("aria-label=\"重新扫描\"") &&
                  resp.contains("aria-label=\"恢复默认\""),
              "GET /m/ apps header icon buttons have aria-label", resp);
        check(resp.contains("const AP_ICON_EDIT") &&
                  resp.contains("const AP_ICON_DONE"),
              "GET /m/ apps edit icon toggles", resp);
        check(resp.contains("id=\"apMask\""), "GET /m/ apps editor modal", resp);
        check(resp.contains("id=\"apSrcList\""), "GET /m/ apps source picker", resp);
        check(resp.contains("data-src=\"startmenu\""), "GET /m/ source start menu", resp);
        check(resp.contains("data-src=\"desktop\""), "GET /m/ source desktop", resp);
        check(resp.contains("开始菜单") && resp.contains("桌面"),
              "GET /m/ source labels", resp);
        // 弹层 UI/UX 打磨：紧凑页签+数量、搜索清空、行内分组/选中反馈、
        // 底部渐隐、就近错误提示、必填未齐时保存禁用。
        check(resp.contains("id=\"apFilterClear\""), "GET /m/ filter clear button", resp);
        check(resp.contains("id=\"apPicked\""), "GET /m/ picked status line", resp);
        check(resp.contains("id=\"apNameErr\"") && resp.contains("id=\"apPathErr\""),
              "GET /m/ inline field errors", resp);
        check(resp.contains("id=\"apCountStart\"") && resp.contains("id=\"apCountDesk\""),
              "GET /m/ source count badges", resp);
        check(resp.contains("class=\"apfade\""), "GET /m/ list bottom fade", resp);
        check(resp.contains("tag.className='tag'"), "GET /m/ source folder tag", resp);
        check(resp.contains("sel.className='sel'"), "GET /m/ selected row feedback", resp);
        check(resp.contains("id=\"apSave\" disabled"), "GET /m/ save disabled by default", resp);
        check(resp.contains("function apUpdateFade"), "GET /m/ scroll fade helper", resp);
        check(resp.contains("function apUpdatePicked"), "GET /m/ picked helper", resp);
        check(resp.contains("function apValidate"), "GET /m/ validation helper", resp);
        check(resp.contains("function apOpenForm"), "GET /m/ apps add form handler", resp);
        check(resp.contains("function apOpenConfirm"), "GET /m/ apps confirm handler", resp);
        check(resp.contains("cmd:'appAdd'"), "GET /m/ apps add wiring", resp);
        check(resp.contains("cmd:'appRemove'"), "GET /m/ apps remove wiring", resp);
        check(resp.contains("cmd:'appHide'"), "GET /m/ apps hide wiring", resp);
        check(resp.contains("cmd:'appRestore'"), "GET /m/ apps restore wiring", resp);
        // 派发页 Agent：横排圆形小图标 + 「编辑/完成」+ − 移除/撤销/+ 恢复。
        check(resp.contains("cmd:'agentHide'"), "GET /m/ dispatch agent hide wiring",
              resp);
        check(resp.contains("cmd:'agentRestore'"),
              "GET /m/ dispatch agent restore wiring", resp);
        check(resp.contains("id=\"agentEditBtn\"") &&
              resp.contains("function renderAgentStrip") &&
              resp.contains("function restoreDispatchAgent") &&
              resp.contains("function hideDispatchAgent"),
              "GET /m/ dispatch edit strip helpers present", resp);
        check(!resp.contains("function agentRestoreChip") &&
              !resp.contains("longPressed"),
              "GET /m/ old long-press chip helpers removed", resp);
        check(resp.contains("cmd:'appRescan'"), "GET /m/ apps rescan wiring", resp);
        check(resp.contains("cmd:'appSources'"), "GET /m/ apps source wiring", resp);
        check(!resp.contains("appPickFile"), "GET /m/ apps no native file picker", resp);
        // 这些只在电脑端有意义，手机端不该出现。
        check(!resp.contains("apphead"), "GET /m/ apps page has no heading text",
              resp);
        check(!resp.contains("id=\"appsFoot\""), "GET /m/ apps has no foot row",
              resp);
        check(!resp.contains("id=\"appsSummary\""),
              "GET /m/ apps has no summary text", resp);
        check(!resp.contains("id=\"appsVoice\""),
              "GET /m/ apps has no voice switch", resp);
        check(!resp.contains("id=\"appsSystem\""),
              "GET /m/ apps has no system switch", resp);
        check(!resp.contains("astate"), "GET /m/ app card has no state text",
              resp);
        // 应用页不能出现状态页的旧标记。
        check(!resp.contains("id=\"pstatus\""), "GET /m/ status page removed",
              resp);
        check(!resp.contains("function renderStatus"), "GET /m/ status renderer removed",
              resp);
        check(!resp.contains(">状态</button>"), "GET /m/ status tab removed", resp);
        // 多选是低频操作，只放在手势提示行右侧；别再回到顶栏跟连接状态抢层级。
        check(resp.contains("<button id=\"multiSw\" aria-pressed=\"false\">多选</button>"),
              "GET /m/ subtle multi toggle", resp);
        check(resp.contains("function syncMultiUi()"), "GET /m/ in-place multi render", resp);
        check(resp.contains("touchcancel"), "GET /m/ touch cancel recovery", resp);
        check(resp.contains("prefers-reduced-motion"), "GET /m/ reduced motion", resp);
        // 手机内核门（2026-11-20）：荣耀/百度浏览器内核报 Chrome 97，没有
        // AbortSignal.timeout（Chrome 103+）。直接调用会抛 TypeError 被 load()
        // 吞成「连不上电脑」，配对永远停在配对屏。只许兜底函数里出现一次
        // （探测它存不存在），调用点一律走 timeoutSignal()。
        check(resp.contains("function timeoutSignal"), "GET /m/ timeout shim", resp);
        check(resp.count("AbortSignal.timeout(") == 1,
              "GET /m/ AbortSignal.timeout only inside shim", resp);
        check(resp.count("timeoutSignal(") >= 3, "GET /m/ all fetches use shim", resp);
        check(resp.contains("pairTech"), "GET /m/ pair diagnostics line", resp);
        // 重复配对：带 #pair= 打开时先探 /m/state，已有有效设备 cookie 就直接
        // 进应用并清掉 hash，不再发 /m/pair 新增记录。
        check(resp.contains("function pairFromLink"), "GET /m/ paired-link guard", resp);
        check(resp.contains("pairFromLink(c)"), "GET /m/ paired-link guard wired", resp);
        check(resp.contains("const r=await fetch('/m/state'"),
              "GET /m/ paired-link probes state first", resp);
        // 设备身份：浏览器 localStorage 生成稳定 UUID 并随配对请求发送。
        check(resp.contains("function ensureDeviceId"),
              "GET /m/ device id helper", resp);
        check(resp.contains("const DEVICE_ID_KEY='armc_did'"),
              "GET /m/ device id storage key", resp);
        check(resp.contains("const deviceId=ensureDeviceId()"),
              "GET /m/ pair sends device id", resp);
        // 原生 select 展开层跟随主题：实色面板底 + 主题字色 + color-scheme。
        check(resp.contains("color-scheme:light"),
              "GET /m/ select color-scheme default", resp);
        check(resp.contains("select option, select optgroup") &&
                  resp.contains("background-color:var(--panel,var(--surface))") &&
                  resp.contains("color:var(--text)"),
              "GET /m/ select options use solid panel + theme text", resp);
        check(resp.contains("s.colorScheme=lum>140?'light':'dark'"),
              "GET /m/ color-scheme follows theme", resp);
        // 停止/插话（2026-11-20）：手机页也要有同一颗键的两副面孔。
        // cRunning 必须按**会话 id** 判（chatSession），别用工单 id——桌面端
        // 就是这么写错的，症状是「插话在、停止没有」。
        check(resp.contains("function cRunning"), "GET /m/ stop gate", resp);
        check(resp.contains("function chatSid"), "GET /m/ session id helper", resp);
        check(resp.contains("C_STOP_SVG"), "GET /m/ stop icon", resp);
        check(resp.contains("cmd:'control',action:'stop'"), "GET /m/ stop wiring", resp);
        check(resp.contains("cmd:'control',action:'steer'"), "GET /m/ steer wiring", resp);
    }));
    // 2. /m 重定向到 /m/。
    seq.add(ask(get("/m"), [](const QByteArray &resp) {
        check(resp.startsWith("HTTP/1.1 301"), "GET /m 301", resp);
        check(resp.contains("Location: /m/"), "GET /m location", resp);
    }));
    // 3. 无令牌读状态 → 401。
    seq.add(ask(get("/m/state"), [](const QByteArray &resp) {
        check(resp.startsWith("HTTP/1.1 401"), "state no token 401", resp);
    }));
    // 4. 桥的 agent 路由永不出现在 LAN 口。
    seq.add(ask(get("/notify"), [](const QByteArray &resp) {
        check(resp.startsWith("HTTP/1.1 404"), "agent route 404", resp);
    }));
    seq.add(ask(post("/command", R"({"action":"关机"})", csrf()),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "command 404", resp);
                }));
    // 5. OPTIONS（CORS 预检）一律 404：不开 CORS。
    seq.add(ask("OPTIONS /m/state HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "options 404", resp);
                }));
    // 6. 动作：有 CSRF 头但无令牌 → 401。
    seq.add(ask(post("/m/action", R"({"cmd":"ack","id":"x"})", csrf()),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "action no token 401",
                          resp);
                }));
    // 7. 配对：没带 CSRF 头 → 403（跨站表单进不来）。
    seq.add(ask(post("/m/pair", R"({"code":"whatever"})"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "pair no csrf 403",
                          resp);
                }));
    // 8. 没开配对窗口时，配对码不对 → 401。
    seq.add(ask(post("/m/pair", R"({"code":"whatever"})", csrf()),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "pair inactive 401",
                          resp);
                }));
    // 9. 开配对窗口 → pairingInfo 有码；正确码 + 设备名 → 200 + Set-Cookie。
    seq.add([&](std::function<void()> next) {
        pairingCode = lan.beginPairing().toUtf8();
        const QJsonObject info = lan.pairingInfo();
        check(info.value(QStringLiteral("active")).toBool(), "pairing active");
        check(info.value(QStringLiteral("code")).toString().toUtf8() ==
                  pairingCode,
              "pairing info code");
        const QByteArray body = QByteArray("{\"code\":\"") + pairingCode +
                                "\",\"name\":\"测试手机\","
                                "\"deviceId\":\"browser-phone-1\"}";
        request(app, port, post("/m/pair", body, csrf()),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "pair 200", resp);
                    check(resp.contains("Set-Cookie: armc_dev="), "pair cookie",
                          resp);
                    check(resp.contains("HttpOnly"), "cookie httponly", resp);
                    check(resp.contains("SameSite=Strict"), "cookie samesite",
                          resp);
                    token = tokenFromResponse(resp);
                    check(!token.isEmpty(), "token parsed", resp);
                    check(persistCalls >= 1, "devicesChanged emitted");
                    check(!persisted.isEmpty(), "devices persisted");
                    const QJsonObject dev = persisted.at(0).toObject();
                    deviceId = dev.value(QStringLiteral("id")).toString();
                    firstPairedAt =
                        dev.value(QStringLiteral("pairedAt")).toString();
                    check(dev.value(QStringLiteral("name")).toString() ==
                              QString::fromUtf8("测试手机"),
                          "device name");
                    check(dev.value(QStringLiteral("ip")).toString() ==
                              QStringLiteral("127.0.0.1"),
                          "device stores peer ip");
                    // 落盘的只能是哈希：原始令牌、配对码、原始 deviceId 都不许出现。
                    const QByteArray dump =
                        QJsonDocument(persisted).toJson();
                    check(!dump.contains(token), "no raw token in persist", dump);
                    check(!dump.contains(pairingCode), "no code in persist",
                          dump);
                    check(!dump.contains("browser-phone-1"),
                          "no raw deviceId in persist", dump);
                    const QByteArray expectHash =
                        QCryptographicHash::hash(token, QCryptographicHash::Sha256)
                            .toHex();
                    check(dev.value(QStringLiteral("tokenHash")).toString() ==
                              QString::fromLatin1(expectHash),
                          "hash stored");
                    const QByteArray expectDeviceHash =
                        QCryptographicHash::hash("browser-phone-1",
                                                 QCryptographicHash::Sha256)
                            .toHex();
                    check(dev.value(QStringLiteral("deviceIdHash")).toString() ==
                              QString::fromLatin1(expectDeviceHash),
                          "deviceId hash stored");
                    // 给 UI 的设备列表不带哈希。
                    const QByteArray uiDump =
                        QJsonDocument(lan.devices()).toJson();
                    check(!uiDump.contains("tokenHash"), "ui devices no tokenHash");
                    check(!uiDump.contains("deviceIdHash"),
                          "ui devices no deviceIdHash");
                },
                next);
    });
    // 9b. 助记词格式 + 空格归一化：12 个词；手机连着打（去空格）也能配对。
    // 同一 IP（127.0.0.1）下另一台手机（不同 deviceId）必须独立成条。
    seq.add([&](std::function<void()> next) {
        const QString code = lan.beginPairing();
        const QStringList words = code.split(QLatin1Char(' '));
        check(words.size() == 6, "pair code is 6 words", code.toUtf8());
        QString noSpace = code;
        noSpace.remove(QLatin1Char(' '));
        const QByteArray body =
            QByteArray("{\"code\":\"") + noSpace.toUtf8() +
            "\",\"deviceId\":\"browser-phone-2\"}";
        request(app, port, post("/m/pair", body, csrf()),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "pair no-space normalized 200", resp);
                    const QJsonArray devs = lan.devices();
                    check(devs.size() == 2,
                          "same-ip different deviceId appended separately",
                          QByteArray::number(devs.size()));
                    const QJsonObject last = devs.last().toObject();
                    check(last.value(QStringLiteral("name")).toString() ==
                              QString::fromUtf8("手机"),
                          "unnamed device falls back to 手机");
                    check(last.value(QStringLiteral("ip")).toString() ==
                              QStringLiteral("127.0.0.1"),
                          "second device shares the same peer ip");
                    secondDeviceId =
                        last.value(QStringLiteral("id")).toString();
                    check(!secondDeviceId.isEmpty() &&
                              secondDeviceId != deviceId,
                          "same-ip devices have distinct record ids");
                    secondToken = tokenFromResponse(resp);
                    check(!secondToken.isEmpty(), "second device token", resp);
                    check(secondToken != token, "same-ip devices have distinct tokens");
                    // 落盘里两台手机都带各自的 deviceIdHash，且 IP 相同。
                    const QJsonObject firstPersisted =
                        persisted.at(0).toObject();
                    const QJsonObject secondPersisted =
                        persisted.at(1).toObject();
                    check(firstPersisted.value(QStringLiteral("ip")).toString() ==
                              QStringLiteral("127.0.0.1") &&
                              secondPersisted.value(QStringLiteral("ip")).toString() ==
                                  QStringLiteral("127.0.0.1"),
                          "same-ip devices both keep ip");
                    const QString h1 = firstPersisted
                                           .value(QStringLiteral("deviceIdHash"))
                                           .toString();
                    const QString h2 = secondPersisted
                                           .value(QStringLiteral("deviceIdHash"))
                                           .toString();
                    check(!h1.isEmpty() && !h2.isEmpty() && h1 != h2,
                          "same-ip devices have distinct deviceIdHash");
                },
                next);
    });
    // 9b1. 同一 IP 的两台手机令牌各自有效。
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/state", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "same-ip phone1 token works", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/state", cookieHeader(secondToken)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "same-ip phone2 token works", resp);
                },
                next);
    });
    // 9b1a. 应用图标路由：免令牌 401；带令牌回 PNG + 缓存头；未知 id 404。
    seq.add(ask(get("/m/appicon?id=chrome"), [](const QByteArray &resp) {
        check(resp.startsWith("HTTP/1.1 401"), "appicon no token 401", resp);
    }));
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/appicon?id=chrome&v=3", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appicon 200", resp);
                    check(resp.contains("Content-Type: image/png"),
                          "appicon is png", resp);
                    check(resp.contains("Cache-Control: private, max-age="),
                          "appicon is privately cacheable", resp);
                    check(resp.contains("X-Content-Type-Options: nosniff"),
                          "appicon nosniff", resp);
                    check(resp.contains("CHROMEICON"), "appicon bytes", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/appicon?id=custom%3Ademo", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "appicon custom id decoded", resp);
                    check(resp.contains("CUSTOMICON"), "appicon custom bytes",
                          resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/appicon?id=missing", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"),
                          "appicon unknown id 404", resp);
                },
                next);
    });
    // 9b1b. 待办头像图标路由 /m/agenticon：免令牌 401；带令牌 200 PNG + 私有缓存 +
    // nosniff；中文 agent 参数 percent 解码；未知宿主 404。
    seq.add(ask(get("/m/agenticon?agent=Qoder.exe"), [](const QByteArray &resp) {
        check(resp.startsWith("HTTP/1.1 401"), "agenticon no token 401", resp);
    }));
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/agenticon?agent=Qoder.exe&v=1", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "agenticon 200", resp);
                    check(resp.contains("Content-Type: image/png"),
                          "agenticon is png", resp);
                    check(resp.contains("Cache-Control: private, max-age="),
                          "agenticon privately cacheable", resp);
                    check(resp.contains("X-Content-Type-Options: nosniff"),
                          "agenticon nosniff", resp);
                    check(resp.contains("QODERAVATAR"), "agenticon bytes", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/agenticon?agent=%E8%87%AA%E5%AE%9A%E4%B9%89%20Agent",
                    cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "agenticon utf8 agent decoded", resp);
                    check(resp.contains("CNAGENTICON"),
                          "agenticon utf8 agent bytes", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/agenticon?agent=unknown.exe", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"),
                          "agenticon unknown agent 404", resp);
                },
                next);
    });
    // 9b2. 同一浏览器（有效设备 cookie）再次配对：复用原记录不新增，令牌轮换，
    // 旧 cookie 立即失效，首次配对时间保留、lastSeen 刷新。
    seq.add([&](std::function<void()> next) {
        const QByteArray oldToken = token;
        retiredToken = oldToken;
        const QString code = lan.beginPairing();
        const QByteArray body = QByteArray("{\"code\":\"") + code.toUtf8() +
                                "\",\"name\":\"测试手机\","
                                "\"deviceId\":\"browser-phone-1\"}";
        request(app, port,
                post("/m/pair", body, csrf() + cookieHeader(oldToken)),
                [&, oldToken](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "re-pair same cookie 200", resp);
                    const QByteArray newToken = tokenFromResponse(resp);
                    check(!newToken.isEmpty(), "re-pair returns new token", resp);
                    check(newToken != oldToken, "re-pair rotates token");
                    check(lan.devices().size() == 2,
                          "re-pair does not append device",
                          QByteArray::number(lan.devices().size()));
                    const QJsonObject first =
                        lan.devices().at(0).toObject();
                    check(first.value(QStringLiteral("id")).toString() ==
                              deviceId,
                          "re-pair keeps device id");
                    check(first.value(QStringLiteral("pairedAt")).toString() ==
                              firstPairedAt,
                          "re-pair keeps original pairedAt");
                    check(first.value(QStringLiteral("lastSeen")).toString() >=
                              firstPairedAt,
                          "re-pair refreshes lastSeen");
                    const QByteArray persistedDump =
                        QJsonDocument(persisted).toJson();
                    const QByteArray oldHash =
                        QCryptographicHash::hash(oldToken,
                                                 QCryptographicHash::Sha256)
                            .toHex();
                    const QByteArray newHash =
                        QCryptographicHash::hash(newToken,
                                                 QCryptographicHash::Sha256)
                            .toHex();
                    check(!persistedDump.contains(oldHash),
                          "old token hash dropped", persistedDump);
                    check(persistedDump.contains(newHash),
                          "new token hash stored");
                    token = newToken;
                },
                next);
    });
    // 9b3. 新令牌可用、旧令牌失效。
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/state", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "re-paired new token works", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/state", cookieHeader(retiredToken)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"),
                          "re-paired old token revoked", resp);
                },
                next);
    });
    // 9b4. 拿不到 deviceId 的老浏览器/localStorage 被清：即使同 IP、同名字
    // 也按新设备新增，绝不凭 IP 合并。
    seq.add([&](std::function<void()> next) {
        const QString code = lan.beginPairing();
        const QByteArray body = QByteArray("{\"code\":\"") + code.toUtf8() +
                                "\",\"name\":\"无标识手机\"}";
        request(app, port, post("/m/pair", body, csrf()),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "no-deviceId pair 200", resp);
                    const QByteArray newToken = tokenFromResponse(resp);
                    check(!newToken.isEmpty(), "no-deviceId device token", resp);
                    const QJsonArray devs = lan.devices();
                    check(devs.size() == 3,
                          "no-deviceId same-ip device appended",
                          QByteArray::number(devs.size()));
                    const QJsonObject last = devs.last().toObject();
                    otherDeviceId =
                        last.value(QStringLiteral("id")).toString();
                    check(!otherDeviceId.isEmpty() &&
                              otherDeviceId != deviceId &&
                              otherDeviceId != secondDeviceId,
                          "no-deviceId device has its own id");
                    check(last.value(QStringLiteral("name")).toString() ==
                              QString::fromUtf8("无标识手机"),
                          "no-deviceId device name kept");
                    check(last.value(QStringLiteral("ip")).toString() ==
                              QStringLiteral("127.0.0.1"),
                          "no-deviceId device still records ip");
                    const QJsonObject persistedLast =
                        persisted.last().toObject();
                    check(!persistedLast.contains(
                              QStringLiteral("deviceIdHash")),
                          "no-deviceId record has no identity hash");
                },
                next);
    });
    // 9b4b. 同一台手机（同 deviceId）cookie 丢了再来配对：复用原记录，只轮换
    // 令牌，不新增一条；旧令牌立即失效。来自同一 IP 也一样。
    seq.add([&](std::function<void()> next) {
        const QString code = lan.beginPairing();
        const QByteArray body = QByteArray("{\"code\":\"") + code.toUtf8() +
                                "\",\"name\":\"手机新版\","
                                "\"deviceId\":\"browser-phone-2\"}";
        const QByteArray oldToken = secondToken;
        retiredToken = oldToken;
        request(app, port, post("/m/pair", body, csrf()),
                [&, oldToken](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "same-deviceId re-pair 200", resp);
                    const QByteArray newToken = tokenFromResponse(resp);
                    check(!newToken.isEmpty(),
                          "same-deviceId re-pair new token", resp);
                    check(newToken != oldToken,
                          "same-deviceId re-pair rotates token");
                    const QJsonArray devs = lan.devices();
                    check(devs.size() == 3,
                          "same-deviceId re-pair does not append device",
                          QByteArray::number(devs.size()));
                    const QJsonObject reused = devs.at(1).toObject();
                    check(reused.value(QStringLiteral("id")).toString() ==
                              secondDeviceId,
                          "same-deviceId re-pair keeps device id");
                    check(reused.value(QStringLiteral("name")).toString() ==
                              QString::fromUtf8("手机新版"),
                          "same-deviceId re-pair updates name");
                    check(reused.value(QStringLiteral("ip")).toString() ==
                              QStringLiteral("127.0.0.1"),
                          "same-deviceId re-pair records current ip");
                    const QByteArray dump =
                        QJsonDocument(persisted).toJson();
                    const QByteArray oldHash =
                        QCryptographicHash::hash(
                            oldToken, QCryptographicHash::Sha256)
                            .toHex();
                    check(!dump.contains(oldHash),
                          "same-deviceId re-pair drops old token hash", dump);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/state", cookieHeader(retiredToken)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"),
                          "same-deviceId re-pair old token revoked", resp);
                },
                next);
    });
    // 9b5. 同 IP、同名的两台不同手机（deviceId 不同）必须各自独立成条：
    // 清理也不能按 IP 或名字把它们合并。
    seq.add([&](std::function<void()> next) {
        const QString code = lan.beginPairing();
        const QByteArray body = QByteArray("{\"code\":\"") + code.toUtf8() +
                                "\",\"name\":\"Android 手机\","
                                "\"deviceId\":\"android-a\"}";
        request(app, port, post("/m/pair", body, csrf()),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "same-name phone A pair 200", resp);
                    const QJsonArray devs = lan.devices();
                    check(devs.size() == 4, "same-name phone A count 4",
                          QByteArray::number(devs.size()));
                    dupFirstId =
                        devs.last().toObject().value(QStringLiteral("id"))
                            .toString();
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        const QString code = lan.beginPairing();
        const QByteArray body = QByteArray("{\"code\":\"") + code.toUtf8() +
                                "\",\"name\":\"Android 手机\","
                                "\"deviceId\":\"android-b\"}";
        request(app, port, post("/m/pair", body, csrf()),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "same-name phone B pair 200", resp);
                    const QJsonArray devs = lan.devices();
                    check(devs.size() == 5, "same-name phone B count 5",
                          QByteArray::number(devs.size()));
                    dupSecondId =
                        devs.last().toObject().value(QStringLiteral("id"))
                            .toString();
                    check(dupSecondId != dupFirstId,
                          "same-name same-ip phones have distinct ids");
                    const QJsonObject a =
                        devs.at(3).toObject();
                    const QJsonObject b =
                        devs.at(4).toObject();
                    check(a.value(QStringLiteral("name")).toString() ==
                              b.value(QStringLiteral("name")).toString() &&
                              a.value(QStringLiteral("ip")).toString() ==
                                  b.value(QStringLiteral("ip")).toString(),
                          "two phones share same name and same ip");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        check(lan.duplicateDeviceCount() == 0,
              "same-name/ip distinct deviceId not counted duplicate");
        const int removed = lan.dedupeDevices();
        check(removed == 0,
              "dedupe does not merge same-name/ip distinct deviceId",
              QByteArray::number(removed));
        const QJsonArray after = lan.devices();
        check(after.size() == 5, "dedupe keeps both distinct phones",
              QByteArray::number(after.size()));
        bool phoneA = false, phoneB = false;
        for (const QJsonValue &value : after) {
            const QString id =
                value.toObject().value(QStringLiteral("id")).toString();
            if (id == dupFirstId) {
                phoneA = true;
            }
            if (id == dupSecondId) {
                phoneB = true;
            }
        }
        check(phoneA && phoneB, "both same-name phones remain after dedupe");
        next();
    });
    // 9b6. 真正的重复（同一 deviceId 两条记录）：清理只留最近访问的一条，
    // 其它不同 deviceId 的手机不动。
    seq.add([&](std::function<void()> next) {
        QJsonArray arranged = persisted;
        QJsonObject older;
        bool found = false;
        for (int i = 0; i < arranged.size(); ++i) {
            QJsonObject d = arranged.at(i).toObject();
            if (d.value(QStringLiteral("id")).toString() == dupSecondId) {
                older = d;
                d.insert(QStringLiteral("lastSeen"),
                         QStringLiteral("2026-03-01T00:00:00Z"));
                arranged.replace(i, d);
                found = true;
                break;
            }
        }
        check(found, "duplicate deviceId fixture located");
        QJsonObject newer = older;
        newer.insert(QStringLiteral("id"), QStringLiteral("c10e0001"));
        newer.insert(QStringLiteral("lastSeen"),
                     QStringLiteral("2026-03-02T00:00:00Z"));
        // 换一个令牌哈希，确保分组只靠同一 deviceIdHash。
        newer.insert(
            QStringLiteral("tokenHash"),
            QString::fromLatin1(
                QCryptographicHash::hash("dup-clone-token",
                                         QCryptographicHash::Sha256)
                    .toHex()));
        arranged.append(newer);
        lan.setDevices(arranged);
        check(lan.duplicateDeviceCount() == 1,
              "same-deviceId duplicate counted (1)");
        const int removed = lan.dedupeDevices();
        check(removed == 1, "dedupe removes same-deviceId duplicate",
              QByteArray::number(removed));
        const QJsonArray after = lan.devices();
        check(after.size() == 5, "dedupe leaves one record per deviceId",
              QByteArray::number(after.size()));
        bool olderGone = true, newerKept = false, originalKept = false;
        bool secondKept = false, otherKept = false;
        for (const QJsonValue &value : after) {
            const QJsonObject d = value.toObject();
            const QString id = d.value(QStringLiteral("id")).toString();
            if (id == dupSecondId) {
                olderGone = false;
            }
            if (id == QStringLiteral("c10e0001")) {
                newerKept = true;
            }
            if (id == deviceId) {
                originalKept = true;
            }
            if (id == secondDeviceId) {
                secondKept = true;
            }
            if (id == otherDeviceId) {
                otherKept = true;
            }
        }
        check(olderGone, "dedupe drops older same-deviceId record");
        check(newerKept, "dedupe keeps most recently seen duplicate");
        check(originalKept && secondKept && otherKept,
              "dedupe leaves other devices untouched");
        check(persisted.size() == 5, "dedupe persists cleaned list",
              QByteArray::number(persisted.size()));
        check(lan.dedupeDevices() == 0, "dedupe is idempotent");
        check(lan.duplicateDeviceCount() == 0, "duplicate count resets to 0");
        next();
    });
    // 9c. 推荐地址排序：192.168 段（若有）必须排在其它网卡前面。
    {
        const QStringList urls = LanWebServer::lanUrls(45916);
        int first192 = -1, firstOther = -1;
        for (int i = 0; i < urls.size(); ++i) {
            if (urls.at(i).contains(QStringLiteral("://192.168."))) {
                if (first192 < 0) first192 = i;
            } else if (firstOther < 0) {
                firstOther = i;
            }
        }
        check(first192 < 0 || firstOther < 0 || first192 < firstOther,
              "192.168 recommended url first");
    }
    // 9d. 上传：无令牌 → 401。
    seq.add(ask(post("/m/upload?id=item-1", "FILEBYTES",
                     csrf() + "X-AgentRMC-Filename: a.png\r\n"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "upload no token 401",
                          resp);
                }));
    // 9e. 上传：有令牌但无 CSRF → 403。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/upload?id=item-1", "FILEBYTES",
                     cookieHeader(token) + "X-AgentRMC-Filename: a.png\r\n"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "upload no csrf 403",
                          resp);
                },
                next);
    });
    // 9f. 上传：令牌+CSRF+有效待办 → 200；id/文件名（percent 解码）/字节都到位。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/upload?id=item-1", "FILEBYTES",
                     cookieHeader(token) + csrf() +
                         "X-AgentRMC-Filename: %E5%9B%BE%E7%89%87.png\r\n"),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "upload 200", resp);
                    check(upId == QStringLiteral("item-1"), "upload id passed");
                    check(upName == QString::fromUtf8("图片.png"),
                          "upload filename percent-decoded");
                    check(upData == QByteArray("FILEBYTES"), "upload bytes passed");
                    check(resp.contains("/inbox/"), "upload path returned", resp);
                },
                next);
    });
    // 9g. 上传：未知待办 → 404。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/upload?id=nope", "X",
                     cookieHeader(token) + csrf() + "X-AgentRMC-Filename: a.png\r\n"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "upload unknown id 404",
                          resp);
                },
                next);
    });
    // 9h. 上传：100KB body（超普通路由 64KB 上限）→ 200，证明上传走放宽的限。
    seq.add([&](std::function<void()> next) {
        const QByteArray big(100 * 1024, 'x');
        request(app, port,
                post("/m/upload?id=item-1", big,
                     cookieHeader(token) + csrf() + "X-AgentRMC-Filename: big.bin\r\n"),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "upload 100KB over 64KB limit ok", resp);
                    check(upData.size() == 100 * 1024, "upload 100KB bytes intact");
                },
                next);
    });
    // 9g2. 上传：没有待办 id、只带 session/project（从派发页直接进会话）→ 200，
    // 上下文原样透传给落盘处理器。这条路径以前只认 id，必 404（2026-11-18 修）。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/upload?session=sess-9&project=D%3A%2Fwork%2Fdemo",
                     "SESSIONBYTES",
                     cookieHeader(token) + csrf() + "X-AgentRMC-Filename: s.txt\r\n"),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "upload by session 200", resp);
                    check(upId.isEmpty(), "upload by session has no id");
                    check(upSession == QStringLiteral("sess-9"),
                          "upload session passed through");
                    check(upProject == QStringLiteral("D:/work/demo"),
                          "upload project percent-decoded");
                    check(upData == QByteArray("SESSIONBYTES"),
                          "upload by session bytes passed");
                },
                next);
    });
    // 9i. 电脑文件列表：无令牌 401；带令牌 200 且定位字段透传。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/files?session=sess-9&project=D%3A%2Fwork%2Fdemo"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "files no token 401",
                          resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/files?session=sess-9&project=D%3A%2Fwork%2Fdemo",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "files 200", resp);
                    check(lastInboxSession == QStringLiteral("sess-9"),
                          "files session passed through");
                    check(lastInboxProject == QStringLiteral("D:/work/demo"),
                          "files project percent-decoded");
                    check(resp.contains("\"a.txt\""), "files body lists name",
                          resp);
                },
                next);
    });
    // 9j. 下载：200 + attachment 头 + 原字节。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=a.txt",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "file 200", resp);
                    check(resp.contains("Content-Disposition: attachment;"),
                          "file is an attachment", resp);
                    check(resp.contains("filename*=UTF-8''a.txt"),
                          "file name in header", resp);
                    check(resp.contains("HELLO"), "file bytes returned", resp);
                    check(lastInboxName == QStringLiteral("a.txt"),
                          "file name passed through");
                },
                next);
    });
    // 9k. 下载：未知文件 → 404（ok=false 一律当没找到，不区分原因）。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=nope.bin",
                    cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "file unknown 404",
                          resp);
                    // 404 必须是**明确的错误响应**：空 body 会被浏览器当成文件
                    // 存成 file.txt（2026-11-20 用户第三次报的症状）。
                    check(resp.contains("Content-Type: application/json"),
                          "404 is json (not a fake file)", resp);
                    check(resp.contains("file_missing"), "404 names the reason",
                          resp);
                },
                next);
    });
    // 9k2. 项目外绝对路径（scope=abs）：中文名不丢、类型/文件名由服务端定。
    // 这三条以前各自出过事（abs 参数被白名单丢掉 → 404 → file.txt；中文名没
    // 进 filename* → 存出来是乱名），所以在这里一起锁死。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&scope=abs"
                    "&abs=D%3A%2FUsers%2FPC%2FDesktop%2FLiquidDesk-1.4.7-B"
                    "%E7%AB%99%E5%B0%81%E9%9D%A2-4x3.jpg",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "abs file 200", resp);
                    check(lastInboxScope == QStringLiteral("abs"),
                          "abs scope passed through");
                    check(lastInboxAbs.endsWith(QStringLiteral("4x3.jpg")),
                          "abs path percent-decoded", lastInboxAbs.toUtf8());
                    check(resp.contains("Content-Type: image/jpeg"),
                          "abs mime from resolved file", resp);
                    check(resp.contains(
                              "filename*=UTF-8''LiquidDesk-1.4.7-B"
                              "%E7%AB%99%E5%B0%81%E9%9D%A2-4x3.jpg"),
                          "abs chinese filename rfc5987", resp);
                    check(resp.contains("Content-Length: 7"),
                          "abs length header", resp);
                },
                next);
    });
    // 9k3. HEAD 探活：与 GET 同头、不返 body。页面靠它避免把 404 存成文件。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                head("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=a.txt",
                     cookieHeader(token)),
                [](const QByteArray &resp) {
                    const int hdrEnd = resp.indexOf("\r\n\r\n");
                    check(resp.startsWith("HTTP/1.1 200"), "head file 200", resp);
                    check(resp.contains("Content-Disposition: attachment;"),
                          "head carries download headers", resp);
                    check(resp.contains("Content-Length: 5"),
                          "head reports size", resp);
                    check(hdrEnd >= 0 && resp.size() == hdrEnd + 4,
                          "head has no body");
                },
                next);
    });
    // 9k9. 「文件在、但不许下」要与「找不到」分得开（2026-12-12 用户实测：无后缀
    // 的图标包被白名单拒了，页面只能报「可能已移动或删除」）。provider 回
    // error=file_refused → 仍是 404 + JSON，但原因码是 file_refused。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=refused.bin",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "refused file 404", resp);
                    check(resp.contains("Content-Type: application/json"),
                          "refused is json (not a fake file)", resp);
                    check(resp.contains("\"error\":\"file_refused\""),
                          "refused names the reason", resp);
                    check(!resp.contains("file_missing"),
                          "refused is not reported as missing", resp);
                },
                next);
    });
    // 9k10. HEAD 是页面探活用的，拿不到 body：原因必须出现在应答头里，
    // GET 也带同一个头（两端一个口径）。找不到的仍是 file_missing。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                head("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=refused.bin",
                     cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "head refused 404", resp);
                    check(resp.contains("X-AgentRMC-Error: file_refused\r\n"),
                          "head carries refused reason header", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                head("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=nope.bin",
                     cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.contains("X-AgentRMC-Error: file_missing\r\n"),
                          "missing file keeps missing reason header", resp);
                },
                next);
    });
    // 9k11. resolve 兜底路由同一套原因码。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                head("/m/file/resolve?scope=abs&abs=D%3A%2Fw%2Frefused.bin",
                     cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "resolve refused 404",
                          resp);
                    check(resp.contains("\"error\":\"file_refused\"") &&
                              resp.contains("X-AgentRMC-Error: file_refused\r\n"),
                          "resolve carries refused reason", resp);
                },
                next);
    });
    // 9k4. 流式下载：provider 只给 filePath，服务端分块边读边发，字节要完整。
    // 这条是「下大文件不再整包进内存」的地基，所以验的是完整性与大小头。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=big.bin",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    const int hdrEnd = resp.indexOf("\r\n\r\n");
                    check(resp.startsWith("HTTP/1.1 200"), "stream file 200", resp);
                    check(resp.contains("Accept-Ranges: bytes"),
                          "stream advertises ranges", resp);
                    check(resp.contains("Content-Length: " +
                                        QByteArray::number(bigBytes.size())),
                          "stream length header", resp);
                    const QByteArray body =
                        hdrEnd >= 0 ? resp.mid(hdrEnd + 4) : QByteArray();
                    check(body.size() == bigBytes.size(),
                          "stream body complete",
                          QByteArray::number(body.size()));
                    check(body == bigBytes, "stream bytes identical");
                },
                next);
    });
    // 9k5. HEAD 大文件：只回头、不返 body，Content-Length 必须是真实大小。
    // 以前 HEAD 也会把整个文件读进内存，下 500MB 等于读两遍盘。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                head("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=big.bin",
                     cookieHeader(token)),
                [&](const QByteArray &resp) {
                    const int hdrEnd = resp.indexOf("\r\n\r\n");
                    check(resp.startsWith("HTTP/1.1 200"), "head big 200", resp);
                    check(resp.contains("Content-Length: " +
                                        QByteArray::number(bigBytes.size())),
                          "head big reports real size", resp);
                    check(hdrEnd >= 0 && resp.size() == hdrEnd + 4,
                          "head big has no body",
                          QByteArray::number(resp.size()));
                },
                next);
    });
    // 9k6. Range：手机端多连接并行下同一个文件就靠它。验 206 + Content-Range
    // + 该区间的字节，以及越界回 416。
    seq.add([&](std::function<void()> next) {
        QByteArray req =
            get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=big.bin",
                cookieHeader(token) + "Range: bytes=100-199\r\n");
        request(app, port, req,
                [&](const QByteArray &resp) {
                    const int hdrEnd = resp.indexOf("\r\n\r\n");
                    check(resp.startsWith("HTTP/1.1 206"), "range 206", resp);
                    check(resp.contains("Content-Range: bytes 100-199/" +
                                        QByteArray::number(bigBytes.size())),
                          "range content-range", resp);
                    check(resp.contains("Content-Length: 100"),
                          "range length", resp);
                    const QByteArray body =
                        hdrEnd >= 0 ? resp.mid(hdrEnd + 4) : QByteArray();
                    check(body == bigBytes.mid(100, 100),
                          "range bytes match the slice",
                          QByteArray::number(body.size()));
                },
                next);
    });
    // 9k7. Range 后缀写法（bytes=-N：最后 N 字节）与越界 416。
    seq.add([&](std::function<void()> next) {
        QByteArray req =
            get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=big.bin",
                cookieHeader(token) + "Range: bytes=-16\r\n");
        request(app, port, req,
                [&](const QByteArray &resp) {
                    const int hdrEnd = resp.indexOf("\r\n\r\n");
                    check(resp.startsWith("HTTP/1.1 206"), "suffix range 206",
                          resp);
                    const QByteArray body =
                        hdrEnd >= 0 ? resp.mid(hdrEnd + 4) : QByteArray();
                    check(body == bigBytes.right(16),
                          "suffix range returns the tail",
                          QByteArray::number(body.size()));
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        QByteArray req =
            get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=big.bin",
                cookieHeader(token) +
                    "Range: bytes=" + QByteArray::number(bigBytes.size() + 10) +
                    "-\r\n");
        request(app, port, req,
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 416"),
                          "out of range 416", resp);
                    check(resp.contains("Content-Range: bytes */" +
                                        QByteArray::number(bigBytes.size())),
                          "416 reports real size", resp);
                },
                next);
    });
    // 9k8 / 9k8b 共用：GET 的包壳长度要和 HEAD 声明的一致。回调是异步回来的，
    // 只能放外层作用域（static，见 9l 的说明）。
    static qint64 zipLen = 0;
    // 9k8. 流式 zip 包壳：.exe 在明文 HTTP 下被 Chrome 拦，服务端拼 store zip。
    // 断言的是 zip 结构（PK\x03\x04 开头、EOCD 收尾、内容长度对得上）。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=tool.exe",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    const int hdrEnd = resp.indexOf("\r\n\r\n");
                    const QByteArray body =
                        hdrEnd >= 0 ? resp.mid(hdrEnd + 4) : QByteArray();
                    check(resp.startsWith("HTTP/1.1 200"), "zip wrap 200", resp);
                    check(resp.contains("Content-Type: application/zip"),
                          "zip wrap type", resp);
                    check(resp.contains("filename*=UTF-8''tool.exe.zip"),
                          "zip wrap name", resp);
                    check(body.startsWith(QByteArray("PK\x03\x04", 4)),
                          "zip local header");
                    check(body.endsWith(QByteArray("PK\x05\x06\x00\x00\x00\x00\x01\x00\x01\x00", 14)) ||
                              body.contains(QByteArray("PK\x05\x06", 4)),
                          "zip EOCD present");
                    // 文件字节必须在 zip 里（store 不压缩，能直接搜到）。
                    check(body.contains(bigBytes.left(64)),
                          "zip carries the file bytes");
                    check(resp.contains("Content-Length: " +
                                        QByteArray::number(body.size())),
                          "zip length matches body", resp);
                    // 包壳实体 Range 不了：带 Range 进来发的是**原始文件**的切片，
                    // 与这里声明的包壳长度对不上。宣传了 Accept-Ranges，页面就会
                    // 4 路并行拼出一份偏短的文件，再整个退回浏览器重下一遍
                    // （进度冲到 75% 归零）。
                    check(!resp.contains("Accept-Ranges"),
                          "zip wrap does not advertise ranges", resp);
                    zipLen = body.size();
                },
                next);
    });
    // 9k8b. 包壳文件的 HEAD：页面下载前先探活，长度必须是**包壳后**的，且同样
    // 不宣传 Range——两条头一起决定页面走「单连接 + 按字节报进度」。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                head("/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=tool.exe",
                     cookieHeader(token)),
                [&](const QByteArray &resp) {
                    const int hdrEnd = resp.indexOf("\r\n\r\n");
                    check(resp.startsWith("HTTP/1.1 200"), "zip wrap head 200", resp);
                    check(zipLen > 0 &&
                              resp.contains("Content-Length: " +
                                            QByteArray::number(zipLen)),
                          "zip wrap head reports wrapped size", resp);
                    check(!resp.contains("Accept-Ranges"),
                          "zip wrap head does not advertise ranges", resp);
                    check(hdrEnd >= 0 && resp.size() == hdrEnd + 4,
                          "zip wrap head has no body",
                          QByteArray::number(resp.size()));
                },
                next);
    });
    // 9l. 流式上传：target 拿文件名 → 字节边收边写盘 → commit 收尾。
    // 这条是「附件不限大小」的地基：内存不随文件大小涨，所以这里验的是
    // 「字节完整落盘」而不是体积上限。
    seq.add([&](std::function<void()> next) {
        static QByteArray streamGot;
        static QString streamName;
        // 注意：request() 是异步的，seq.add 的 lambda 会先返回。provider 里
        // 引用的路径必须是 static（或堆），否则回调回来时局部对象已经析构——
        // 第一版就这么 0xC0000409 的。
        static QString tmpPath = QDir::tempPath() + "/armc-stream-test.part";
        QFile::remove(tmpPath);
        lan.setUploadStreamProviders(
            [](const QJsonObject &meta, const QString &filename) {
                Q_UNUSED(meta)
                streamName = filename;
                return tmpPath;
            },
            [&](const QJsonObject &meta, const QString &tmp,
                const QString &filename) {
                Q_UNUSED(meta)
                QFile f(tmp);
                if (f.open(QIODevice::ReadOnly)) {
                    streamGot = f.readAll();
                }
                return QJsonObject{{QStringLiteral("ok"), true},
                                   {QStringLiteral("code"), 200},
                                   {QStringLiteral("path"), tmp},
                                   {QStringLiteral("name"), filename},
                                   {QStringLiteral("size"),
                                    static_cast<double>(streamGot.size())}};
            });
        static const QByteArray payload(200 * 1024, 'S');
        QByteArray req =
            "POST /m/upload?session=sess-9&project=D%3A%2Fwork%2Fdemo HTTP/1.1\r\n";
        req += "Host: 127.0.0.1\r\n";
        req += "Content-Length: " + QByteArray::number(payload.size()) + "\r\n";
        req += "X-AgentRMC-Filename: stream.bin\r\n";
        req += cookieHeader(token);
        req += "\r\n";
        req += payload;
        request(app, port, req,
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "stream upload 200",
                          resp);
                    check(streamName == QStringLiteral("stream.bin"),
                          "stream target 拿到文件名");
                    check(streamGot.size() == payload.size(),
                          "stream 落盘字节数与 Content-Length 一致",
                          QByteArray::number(streamGot.size()));
                    check(streamGot == payload, "stream 字节内容没被截断/串位");
                    QFile::remove(tmpPath);
                    // 用完立刻拆掉，别让后面的 413 用例误走流式分支。
                    lan.setUploadStreamProviders(nullptr, nullptr);
                },
                next);
    });
    // 9m. 流式上传中途断连：.part 要删掉，不能留半成品。
    // 这里刻意用 processEvents 同步驱动：异步 lambda 捕获栈上的 QTcpSocket
    // 会在回调触发时悬垂（第一版就是这么段错误的）。
    seq.add([&](std::function<void()> next) {
        static QString tmpPath = QDir::tempPath() + "/armc-stream-abort.part";
        QFile::remove(tmpPath);
        lan.setUploadStreamProviders(
            [](const QJsonObject &, const QString &) { return tmpPath; },
            [](const QJsonObject &, const QString &, const QString &) {
                return QJsonObject{{QStringLiteral("ok"), true}};
            });
        {
            QTcpSocket probe;
            probe.connectToHost(QHostAddress::LocalHost,
                                static_cast<quint16>(lan.port()));
            if (!probe.waitForConnected(2000)) {
                check(false, "stream abort 用例连不上服务端");
            } else {
                // 声明 1MB 只发 4KB 就断：服务端应停在 streams_ 里等后续。
                QByteArray head =
                    "POST /m/upload?session=sess-9 HTTP/1.1\r\nHost: 127.0.0.1\r\n";
                head += "Content-Length: 1048576\r\n";
                head += "X-AgentRMC-Filename: half.bin\r\n";
                head += cookieHeader(token);
                head += "\r\n";
                probe.write(head);
                probe.write(QByteArray(4096, 'H'));
                probe.flush();
                probe.waitForBytesWritten(1000);
                QElapsedTimer t;
                t.start();
                while (t.elapsed() < 400) {
                    QCoreApplication::processEvents();
                }
                probe.abort();
                while (t.elapsed() < 1200) {
                    QCoreApplication::processEvents();
                }
                check(!QFileInfo::exists(tmpPath),
                      "断连后 .part 被清掉，不留半成品");
            }
        }
        lan.setUploadStreamProviders(nullptr, nullptr);
        next();
    });
    // 9n-9q. 分片上传：init → chunk(PUT)×2 → done，字节按序拼对。
    // provider 里的状态必须是 static：request() 是异步的，捕获局部变量会悬垂。
    seq.add([&](std::function<void()> next) {
        static QMap<int, QByteArray> got;
        got.clear();
        lan.setChunkUploadProviders(
            [](const QJsonObject &meta, const QString &filename, qint64 size) {
                Q_UNUSED(meta)
                LanWebServer::ChunkInit out;
                if (filename.isEmpty() || size <= 0) {
                    out.error = QStringLiteral("bad");
                    return out;
                }
                out.ok = true;
                out.uploadId = QStringLiteral("up-test");
                out.chunkSize = 4;
                out.chunks = static_cast<int>((size + 3) / 4);
                return out;
            },
            [](const QString &, int index, const QByteArray &data) {
                got.insert(index, data);
                return QJsonObject{{QStringLiteral("ok"), true},
                                   {QStringLiteral("received"), got.size()}};
            },
            [](const QString &) {
                QByteArray all;
                for (auto it = got.cbegin(); it != got.cend(); ++it) {
                    all += it.value();
                }
                return QJsonObject{{QStringLiteral("ok"), all.size() == 8},
                                   {QStringLiteral("path"), QStringLiteral("X:/p")},
                                   {QStringLiteral("name"), QStringLiteral("a.bin")},
                                   {QStringLiteral("size"), all.size()},
                                   {QStringLiteral("all"), QString::fromLatin1(all)}};
            },
            [](const QString &) { got.clear(); });
        const QByteArray body =
            R"({"session":"sess-9","name":"a.bin","size":8})";
        QByteArray req = "POST /m/upload/init HTTP/1.1\r\nHost: 127.0.0.1\r\n";
        req += "X-Requested-With: fetch\r\n";
        req += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        req += cookieHeader(token);
        req += "\r\n";
        req += body;
        request(app, port, req,
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "chunk init 200", resp);
                    check(resp.contains("\"chunks\":2"), "chunk init 按 4B 切片 = 2 片",
                          resp);
                    check(resp.contains("up-test"), "chunk init 回 uploadId", resp);
                },
                next);
    });
    const auto putChunk = [&](int index, const QByteArray &data,
                              std::function<void(const QByteArray &)> onResp,
                              std::function<void()> next) {
        QByteArray req = "PUT /m/upload/chunk?upload=up-test&index=" +
                         QByteArray::number(index) + " HTTP/1.1\r\n";
        req += "Host: 127.0.0.1\r\nX-Requested-With: fetch\r\n";
        req += "Content-Length: " + QByteArray::number(data.size()) + "\r\n";
        req += cookieHeader(token);
        req += "\r\n";
        req += data;
        request(app, port, req, onResp, next);
    };
    seq.add([&](std::function<void()> next) {
        putChunk(0, "AAAA",
                 [](const QByteArray &resp) {
                     check(resp.startsWith("HTTP/1.1 200"), "chunk 0 写入 200", resp);
                 },
                 next);
    });
    seq.add([&](std::function<void()> next) {
        putChunk(1, "BBBB",
                 [](const QByteArray &resp) {
                     check(resp.startsWith("HTTP/1.1 200"), "chunk 1 写入 200", resp);
                 },
                 next);
    });
    seq.add([&](std::function<void()> next) {
        const QByteArray body = R"({"uploadId":"up-test"})";
        QByteArray req = "POST /m/upload/done HTTP/1.1\r\nHost: 127.0.0.1\r\n";
        req += "X-Requested-With: fetch\r\n";
        req += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        req += cookieHeader(token);
        req += "\r\n";
        req += body;
        request(app, port, req,
                [&lan](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "chunk done 200", resp);
                    check(resp.contains("AAAABBBB"), "done 时两片按序拼对", resp);
                    lan.setChunkUploadProviders(nullptr, nullptr, nullptr,
                                                nullptr);
                },
                next);
    });
    // 10. cookie 鉴权读状态。
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/state", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "state cookie 200",
                          resp);
                    check(resp.contains("\"meta\""), "state payload", resp);
                },
                next);
    });
    // 11. 头令牌鉴权（等价路径）。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/state", "X-AgentRMC-Token: " + token + "\r\n"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "state header 200",
                          resp);
                },
                next);
    });
    // 12. 假令牌 → 401。
    seq.add(ask(get("/m/state", cookieHeader("deadbeef")),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "bad token 401",
                          resp);
                }));
    // 13. 白名单内动作 → 处理器收到。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"ack","id":"x"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "ack 200", resp);
                    check(lastCmd == QStringLiteral("ack"), "ack handler");
                    check(actionCalls == 1, "action call count");
                },
                next);
    });
    // 14. 白名单外动作 → 403 且处理器不被调用（手机不能升级插件/改键）。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"sysUpgrade"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "sysUpgrade 403",
                          resp);
                    check(actionCalls == 1, "blocked action not executed");
                },
                next);
    });
    // 15. 有令牌但没 CSRF 头的 POST → 403。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"ack","id":"x"})",
                     cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "action no csrf 403",
                          resp);
                    check(actionCalls == 1, "csrf blocked not executed");
                },
                next);
    });
    // 16. 跨站 Origin → 403。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"ack","id":"x"})",
                     csrf() + cookieHeader(token) +
                         "Origin: http://evil.example\r\n"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "evil origin 403",
                          resp);
                },
                next);
    });
    // 17. 任意会话派发在 LAN 白名单内：手机派发页不依赖待办 id。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action",
                     R"({"cmd":"dispatchSession","agent":"WorkBuddy.exe","session":"sess-1","text":"跑一下测试"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "dispatchSession 200", resp);
                    check(lastCmd == QStringLiteral("dispatchSession"),
                          "dispatchSession handler");
                    check(actionCalls == 2, "dispatchSession call count");
                },
                next);
    });
    // 17b. 应用页动作：点卡启动（appOpen）+ 纯数据编辑（appAdd / appRemove /
    // appHide / appRestore / appRescan / appSources）。appVoice / appSystem
    // 两个开关只在电脑端应用页，手机端不画，仍不在 LAN 白名单内。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appOpen","id":"browser"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appOpen 200", resp);
                    check(lastCmd == QStringLiteral("appOpen"), "appOpen handler");
                    check(actionCalls == 3, "appOpen call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appVoice","on":false})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "appVoice 403", resp);
                    check(actionCalls == 3, "appVoice blocked not executed");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appSystem","on":false})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "appSystem 403", resp);
                    check(actionCalls == 3, "appSystem blocked not executed");
                },
                next);
    });
    // 应用页编辑动作（添加/移除自定义/隐藏内置/恢复默认/扫描/来源目录）在
    // 白名单内，走纯数据接口（不弹 Qt 对话框），返回值原样回给手机。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action",
                     R"({"cmd":"appAdd","name":"My Tool","path":"C:/Tools/MyTool.exe","aliases":["tool","我的工具"]})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appAdd 200", resp);
                    check(lastCmd == QStringLiteral("appAdd"), "appAdd handler");
                    check(lastAction.value(QStringLiteral("name")).toString() ==
                              QStringLiteral("My Tool") &&
                              lastAction.value(QStringLiteral("path")).toString() ==
                                  QStringLiteral("C:/Tools/MyTool.exe") &&
                              lastAction.value(QStringLiteral("aliases")).toArray().size() == 2,
                          "appAdd fields passthrough");
                    check(actionCalls == 4, "appAdd call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appAdd"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 400"), "appAdd invalid 400", resp);
                    check(resp.contains("\"ok\":false") &&
                              resp.contains("名称和路径都要填"),
                          "appAdd error passthrough", resp);
                    check(actionCalls == 5, "appAdd invalid call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appSources","source":"startmenu"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appSources 200", resp);
                    check(lastCmd == QStringLiteral("appSources"), "appSources handler");
                    check(lastAction.value(QStringLiteral("source")).toString() ==
                              QStringLiteral("startmenu"),
                          "appSources source passthrough");
                    check(resp.contains("TestApp") &&
                              resp.contains("TestApp.lnk") &&
                              resp.contains("工具"),
                          "appSources items+folder passthrough", resp);
                    check(actionCalls == 6, "appSources call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action",
                     R"({"cmd":"appRemove","name":"My Tool","path":"C:/Tools/MyTool.exe"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appRemove 200", resp);
                    check(lastCmd == QStringLiteral("appRemove"), "appRemove handler");
                    check(actionCalls == 7, "appRemove call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appHide","id":"chrome"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appHide 200", resp);
                    check(lastCmd == QStringLiteral("appHide"), "appHide handler");
                    check(actionCalls == 8, "appHide call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appRestore"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appRestore 200", resp);
                    check(lastCmd == QStringLiteral("appRestore"), "appRestore handler");
                    check(actionCalls == 9, "appRestore call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appRescan"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "appRescan 200", resp);
                    check(lastCmd == QStringLiteral("appRescan"), "appRescan handler");
                    check(actionCalls == 10, "appRescan call count");
                },
                next);
    });
    // 手选本机文件会在 PC 弹系统文件框，绝不进手机白名单。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"appPickFile"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 403"), "appPickFile 403", resp);
                    check(actionCalls == 10, "appPickFile blocked not executed");
                },
                next);
    });
    // 17b. 派发页移除/恢复 Agent（已卸载宿主还占着目录）：纯改 ui 配置，
    // 不删会话、不弹 Qt 对话框，在白名单内；exe 参数原样透传给处理器。
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"agentHide","exe":"Qoder.exe"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "agentHide 200", resp);
                    check(lastCmd == QStringLiteral("agentHide"), "agentHide handler");
                    check(lastAction.value(QStringLiteral("exe")).toString() ==
                              QStringLiteral("Qoder.exe"),
                          "agentHide exe passthrough");
                    check(actionCalls == 11, "agentHide call count");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                post("/m/action", R"({"cmd":"agentRestore"})",
                     csrf() + cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "agentRestore 200", resp);
                    check(lastCmd == QStringLiteral("agentRestore"),
                          "agentRestore handler");
                    check(actionCalls == 12, "agentRestore call count");
                },
                next);
    });
    // 17c. 慢 action（provider 里跑嵌套事件循环）超过半截请求超时：在途请求
    // 不能被掐断。原来 10s 定时器把 buffer 还挂着的请求直接 drop，手机只看到
    // HTTP 0（2026-12-26 WorkBuddy 更新后进程名对不上，派发阻塞 9s+ 触发）。
    seq.add([&](std::function<void()> next) {
        qputenv("AGENTRMC_LAN_STALE_MS", "300");
        slowActionMs = 900;
        request(app, port,
                post("/m/action", R"({"cmd":"ack","id":"slow"})",
                     csrf() + cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"),
                          "slow action survives stale timeout", resp);
                    check(resp.contains("\"ok\":true"), "slow action 200 body",
                          resp);
                },
                [&, next] {
                    qunsetenv("AGENTRMC_LAN_STALE_MS");
                    next();
                });
    });
    // 18. 聊天页记录路由：无令牌 401；有令牌 200 且分页参数透传；未知待办 404。
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/transcript?id=item-1"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "transcript no token 401",
                          resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/transcript?id=item-1&offset=50&limit=20",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "transcript 200", resp);
                    check(resp.contains("item-1"), "transcript payload", resp);
                    check(lastTranscriptId == QStringLiteral("item-1"),
                          "transcript id passthrough");
                    check(lastOffset == 50, "transcript offset passthrough");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/transcript?id=nope", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "transcript unknown 404",
                          resp);
                },
                next);
    });
    // 18b. 会话目录与任意会话记录：鉴权、参数透传、未知会话 404。
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/sessions"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"),
                          "sessions no token 401", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/sessions", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "sessions 200", resp);
                    check(resp.contains("会话目录测试"), "sessions payload", resp);
                    check(resp.contains("WorkBuddy.exe"), "sessions agent", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/session?exe=WorkBuddy.exe&session=sess-1&offset=20&limit=10",
                    cookieHeader(token)),
                [&](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "session 200", resp);
                    check(lastSessionExe == QStringLiteral("WorkBuddy.exe"),
                          "session exe passthrough");
                    check(lastSessionId == QStringLiteral("sess-1"),
                          "session id passthrough");
                    check(lastSessionOffset == 20, "session offset passthrough");
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/session?exe=WorkBuddy.exe",
                               cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 400"),
                          "session missing id 400", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/session?exe=WorkBuddy.exe&session=nope",
                    cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"),
                          "session unknown 404", resp);
                },
                next);
    });
    // 19. 主题素材：正常图 200；越界（../ 与编码变体）404；非图 404；无令牌 401。
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/theme/ok.png", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "theme 200", resp);
                    check(resp.contains("image/png"), "theme type", resp);
                    check(resp.contains("PNGTESTBYTES"), "theme body", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/theme/../secret.txt", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "traversal 404",
                          resp);
                    check(!resp.contains("TOPSECRET"), "no leak", resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port,
                get("/m/theme/%2e%2e/secret.txt", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 404"), "encoded traversal 404",
                          resp);
                },
                next);
    });
    seq.add([&](std::function<void()> next) {
        request(app, port, get("/m/theme/ok.png"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "theme no token 401",
                          resp);
                },
                next);
    });
    // 回归（2026-12-05 22:10 装机版崩溃，0xc0000005 落在 QIODevice::write）：
    // provider 内部套事件循环时（主窗 handleWebAction 里就有 processEvents 和
    // 模态框），客户端断开会被回收；provider 返回后再写响应不能踩野指针。
    // 必须排在吊销用例之前——那之后没有可用令牌。
    //
    // 2026-12-12 补强：光有 live_ 守卫不够，这个用例自己约 1/5 概率段错误。
    // 嵌套循环把 disconnected → deleteLater 就地执行，连接在循环里就被析构；
    // provider 返回后 Qt 自己的 socket 读路径还在 readyRead 发射里没退完，接着
    // 对已析构的对象发下一个信号（channelReadyRead）就崩——那是 Qt 栈上的一帧，
    // 我们这边的守卫够不着。释放后使用只在内存恰好被复用时才表现成崩溃，所以
    // 这里不再赌「进程没崩」，直接断言性质：provider 的嵌套循环退出来之后，
    // 服务端这条连接**还没有被析构**。
    seq.add([&](std::function<void()> next) {
        auto providerRan = std::make_shared<bool>(false);
        auto clientPort = std::make_shared<quint16>(0);
        auto located = std::make_shared<bool>(false);
        // 服务端那一侧的 socket 是 lan 的孙子女，测试里找得到它。
        auto serverSide = std::make_shared<QPointer<QTcpSocket>>();
        auto aliveAfterLoop = std::make_shared<bool>(false);
        lan.setStateProvider([&, providerRan, clientPort, located, serverSide,
                              aliveAfterLoop] {
            *providerRan = true;
            // 按客户端源端口对上这条连接在服务端那一侧的 socket。
            const QList<QTcpSocket *> accepted =
                lan.findChildren<QTcpSocket *>();
            for (QTcpSocket *s : accepted) {
                if (*clientPort != 0 && s->peerPort() == *clientPort) {
                    *serverSide = s;
                    *located = true;
                }
            }
            // 必须是真事件循环：QMessageBox::exec / QProcess::waitForFinished
            // 就是这种。processEvents() 不处理 DeferredDelete，deleteLater
            // 不会真的执行，socket 也就不会被回收（那就测不出问题了）。
            QEventLoop loop;
            QTimer::singleShot(150, &loop, &QEventLoop::quit);
            loop.exec();
            // 客户端早已断开，FIN 也处理完了：这条连接此刻必须还在。
            *aliveAfterLoop = (*serverSide != nullptr);
            return QStringLiteral("{\"ok\":true}");
        });
        auto *socket = new QTcpSocket(&app);
        QObject::connect(socket, &QTcpSocket::connected, socket,
                         [&, socket, clientPort] {
                             *clientPort = socket->localPort();
                             socket->write(get("/m/state", cookieHeader(token)));
                             socket->disconnectFromHost();  // 不等响应
                         });
        QObject::connect(socket, &QTcpSocket::disconnected, socket,
                         [socket] { socket->deleteLater(); });
        socket->connectToHost(QHostAddress::LocalHost, port);
        QTimer::singleShot(500, &app, [&, next, providerRan, located, serverSide,
                                       aliveAfterLoop] {
            check(*providerRan, "provider ran with nested loop");
            check(*located, "server side socket located");
            check(*aliveAfterLoop,
                  "connection NOT destroyed inside provider's nested loop");
            // 处理链退完之后才回收：到这一步（500ms 后）它应该已经析构了，
            // 不能因为「延后」就一直挂着。
            check(serverSide->isNull(),
                  "connection reclaimed after handler unwound");
            lan.setStateProvider([] { return QStringLiteral("{}"); });
            request(app, port, get("/m/"),
                    [](const QByteArray &resp) {
                        check(resp.startsWith("HTTP/1.1 200"),
                              "alive after abort inside provider", resp);
                    },
                    next);
        });
    });
    // 24. 流式下载在途时关服务：sends_ 要跟着清（以前 stop 只清 buffers_/
    //     streams_/drain_，SendState 和它的 QFile 一起漏，句柄不关；地址被
    //     新连接复用时还会串到旧状态上）。
    seq.add([&](std::function<void()> next) {
        auto *socket = new QTcpSocket(&app);
        auto *buf = new QByteArray();
        auto stopped = std::make_shared<bool>(false);
        QObject::connect(socket, &QTcpSocket::connected, socket,
                         [&, socket] {
                             socket->write(get(
                                 "/m/file?session=sess-9&project=D%3A%2Fwork%2Fdemo&name=big.bin",
                                 cookieHeader(token)));
                         });
        QObject::connect(socket, &QTcpSocket::readyRead, socket,
                         [&, socket, buf, stopped, next] {
                             buf->append(socket->readAll());
                             if (*stopped || buf->size() < 4096) {
                                 return;
                             }
                             *stopped = true;
                             lan.stop();
                             check(!lan.isRunning(), "stop mid download");
                             socket->abort();
                             delete buf;
                             socket->deleteLater();
                             QTimer::singleShot(100, &app, [&, next] {
                                 check(lan.start(port),
                                       "restart after mid-download stop");
                                 request(app, port, get("/m/"),
                                         [](const QByteArray &resp) {
                                             check(resp.startsWith(
                                                       "HTTP/1.1 200"),
                                                   "alive after mid stop", resp);
                                         },
                                         next);
                             });
                         });
        socket->connectToHost(QHostAddress::LocalHost, port);
    });

    // 18. 配对码过期 → 401。
    seq.add([&](std::function<void()> next) {
        lan.setPairingTtlMs(1);
        const QByteArray shortCode = lan.beginPairing().toUtf8();
        QTimer::singleShot(60, &app, [&, shortCode, next] {
            const QByteArray body =
                QByteArray("{\"code\":\"") + shortCode + "\"}";
            request(app, port, post("/m/pair", body, csrf()),
                    [](const QByteArray &resp) {
                        check(resp.startsWith("HTTP/1.1 401"), "expired 401",
                              resp);
                    },
                    next);
        });
    });
    // 19. 吊销 → 旧令牌立即失效。
    seq.add([&](std::function<void()> next) {
        check(lan.revokeDevice(deviceId), "revoke ok");
        check(!lan.revokeDevice(deviceId), "revoke twice false");
        request(app, port, get("/m/state", cookieHeader(token)),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 401"), "revoked 401", resp);
                },
                next);
    });
    // 20. 防爆破：连续错码到第 5 次后锁 15 分钟（429）。前面过期测试已计 1 次失败。
    seq.add([&](std::function<void()> next) {
        lan.setPairingTtlMs(10 * 60 * 1000);
        lan.beginPairing();
        auto attempt = std::make_shared<std::function<void(int)>>();
        *attempt = [&, attempt, next](int i) {
            if (i >= 8) {
                check(false, "lockout never triggered");
                next();
                return;
            }
            request(app, port,
                    post("/m/pair", R"({"code":"wrong"})", csrf()),
                    [&, attempt, next, i](const QByteArray &resp) {
                        if (resp.startsWith("HTTP/1.1 429")) {
                            check(i >= 3, "lockout after enough failures",
                                  QByteArray::number(i));
                            next();
                            return;
                        }
                        check(resp.startsWith("HTTP/1.1 401"),
                              "wrong code 401", resp);
                        (*attempt)(i + 1);
                    },
                    [] {});
        };
        (*attempt)(0);
    });
    // 21. 超大 body → 413。
    seq.add(ask(post("/m/pair", QByteArray(70000, 'x'), csrf()),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 413"), "big body 413",
                          resp);
                }));
    // 22. 关服务 → 端口拒连；再开 → 恢复。
    seq.add([&](std::function<void()> next) {
        lan.stop();
        check(!lan.isRunning(), "stopped");
        auto *socket = new QTcpSocket(&app);
        QObject::connect(socket, &QTcpSocket::errorOccurred, socket,
                         [socket, next](QAbstractSocket::SocketError error) {
                             check(error == QAbstractSocket::ConnectionRefusedError,
                                   "port closed after stop");
                             socket->deleteLater();
                             next();
                         });
        socket->connectToHost(QHostAddress::LocalHost, port);
    });
    seq.add([&](std::function<void()> next) {
        check(lan.start(port), "restart on same port");
        request(app, port, get("/m/"),
                [](const QByteArray &resp) {
                    check(resp.startsWith("HTTP/1.1 200"), "alive again", resp);
                },
                next);
    });


    seq.start([&] {
        lan.stop();
        std::printf(ok ? "ALL PASS lanweb (%d checks)\n"
                       : "FAIL lanweb (%d checks)\n",
                    checks);
        std::fflush(stdout);
        QCoreApplication::exit(ok ? 0 : 1);
    });

    return app.exec();
}
