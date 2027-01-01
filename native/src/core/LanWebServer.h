#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>

class QFile;
class QTcpServer;
class QTcpSocket;

// 局域网手机遥控口（移动端 M1）：监听 0.0.0.0:45916，**默认关闭**，系统页
// 「手机访问」显式打开。与 AgentBridge（127.0.0.1:45915）是双端口双信任区：
// 桥是无鉴权本机 IPC（hooks/插件专用，保持回环不动）；这个口暴露给局域网，
// 除静态页与配对外全路由要设备令牌。方案见 docs/mobile-lan-web-plan.md。
//   GET  /m/            → 手机页（静态 HTML，免鉴权；数据全走下面的路由）
//   POST /m/pair        {"code":"配对码","name":"设备名","deviceId":"浏览器UUID"}
//                       → 换设备令牌（Set-Cookie）；有效设备令牌或同一 deviceId
//                       再配对时复用原记录并轮换令牌，不按 IP/名字合并；设备记录
//                       带 ip 仅作展示/排查，不参与身份判定
//   GET  /m/state       → 裁剪版外壳状态 JSON（work/health/events/theme/dispatch/meta）
//   GET  /m/sessions    → 最近会话目录（按 Agent 分组，手机派发页用）
//   GET  /m/session     ?exe=&session=&offset=&limit= → 任意会话聊天记录
//   POST /m/action      {"cmd":"ack|dispatch|dispatchSession|open|app…",…}
//                       → 白名单校验后转主窗 handleWebAction / handleAppAction
//                         （与桌面外壳同一入口，页面里不另起状态机；做完桌面
//                         外壳自动跟着刷新；应用页编辑直接回结果 JSON）
//   GET  /m/theme/<rel> → 主题素材（仅 png/jpg/jpeg/webp/gif，禁路径越界）
//   GET  /m/appicon?id= → 应用图标 PNG（高 DPI 版，浏览器按 URL 缓存；轮询里
//                         不再背 base64 图标，只给这个带 ?v= 的地址）
//   GET  /m/agenticon?agent= → 待办页宿主真实图标 PNG（前端 CSS 圆形裁剪）
// 安全：配对码 128-bit 随机、10 分钟有效；设备令牌存 SHA-256 哈希、可吊销；
// 每 IP 配对失败 5 次锁 15 分钟；POST 一律要自定义头（CSRF 闸）；不开 CORS；
// 令牌/配对码不落日志。桥的 agent 侧路由（/notify /command /dispatch/* …）
// 永不出现在这个口上。
class LanWebServer final : public QObject {
    Q_OBJECT

public:
    static constexpr quint16 kPort = 45916;

    explicit LanWebServer(QObject *parent = nullptr);

    // 起监听（0.0.0.0）；失败（端口被占等）返回 false。port=0 自动选空闲口（测试用）。
    bool start(quint16 port = kPort);
    void stop();
    bool isRunning() const { return server_ != nullptr; }
    // 实际监听端口（start(0) 时有意义）。
    quint16 port() const;

    // GET /m/state 的应答来源（主窗接 lanShellState）；缺省回 "{}"。
    void setStateProvider(std::function<QString()> provider);
    // GET /m/transcript?id=&offset=&limit= 的应答来源（聊天页分页记录）；
    // 返回空串＝待办不存在，服务端回 404。
    void setTranscriptProvider(
        std::function<QString(const QString &id, int offset, int limit)> provider);
    // GET /m/sessions 的应答来源（手机派发页的 Agent/项目/会话目录）。
    void setSessionListProvider(std::function<QString()> provider);
    // GET /m/session?exe=&session=&offset=&limit= 的应答来源；空串 → 404。
    void setSessionTranscriptProvider(
        std::function<QString(const QString &agentExe, const QString &sessionId,
                              int offset, int limit)> provider);
    // POST /m/upload 的落盘处理器：把手机传来的文件存进该会话的 inbox，返回
    // {ok, path, code}（path 为 PC 绝对路径，供派发文本引用）。meta 带定位信息：
    // {id（待办 id，可空）, session, project, exe}——从派发页直接进的会话没有
    // 待办 id，只能按 session/project 定位，不能只看 id。
    void setUploadHandler(
        std::function<QJsonObject(const QJsonObject &meta,
                                  const QByteArray &data)> handler);
    // 流式上传（/m/upload，单连接边收边写盘）。
    void setUploadStreamProviders(
        std::function<QString(const QJsonObject &meta, const QString &filename)>
            target,
        std::function<QJsonObject(const QJsonObject &meta, const QString &tmpPath,
                                  const QString &filename)> commit);
    // 分片上传（大文件并发 + 断点续传）：手机把文件切片，几条连接同时 PUT，
    // 服务端逐片落盘、最后一次合并。并发能把 WiFi 上行跑满，重试只补缺的片。
    //   init  ：建会话，回 {ok, uploadId, chunkSize, chunks}
    //   chunk ：写一片（uploadId/index/data），回 {ok, received, chunks}
    //   done  ：按序合并，回 {ok, path, name, size}
    //   abort ：放弃，清掉分片目录
    struct ChunkInit {
        bool ok = false;
        QString uploadId;
        int chunkSize = 8 * 1024 * 1024;
        int chunks = 0;
        int received = 0;  // 续传：服务端已有的分片数
        QString error;
    };
    void setChunkUploadProviders(
        std::function<ChunkInit(const QJsonObject &meta, const QString &filename,
                                qint64 size)> init,
        std::function<QJsonObject(const QString &uploadId, int index,
                                  const QByteArray &data)> chunk,
        std::function<QJsonObject(const QString &uploadId)> done,
        std::function<void(const QString &uploadId)> abortFn);
    // GET /m/files 的应答来源（JSON 字符串）：列会话 inbox，meta 同 /m/upload。
    void setInboxListProvider(std::function<QString(const QJsonObject &meta)> provider);
    // GET /m/file 的下载体。两种形态，二选一：
    //   data     —— 内存体（主题素材 / JSON / 很小的文件）；
    //   filePath —— 磁盘文件，**服务端按 256KB 分块边读边发**，内存恒定。
    // 以前只有 data 一条路，provider 得 readAll() 整个文件，服务端再拼一份
    // 「头+body」的完整响应：下 500MB 峰值内存约 1GB，而且是整包一次性
    // write 进 Qt 写缓冲，主窗界面跟着卡。现在大文件一律走 filePath。
    struct Download {
        bool ok = false;
        QString name;
        QByteArray contentType;
        QByteArray data;   // filePath 为空时用它
        QString filePath;  // 非空 → 从磁盘流式发送
        qint64 size = 0;   // 实体字节数（filePath 时是文件大小）
        // Chrome 在明文 HTTP 下拦 .exe/.msi/.apk：包一层 store 模式 zip。
        // 流式发送时由服务端拼 [local header][文件字节][central dir][EOCD]，
        // 全程不进内存（CRC 由 provider 边读边算好传进来）。
        bool zipWrap = false;
        QString zipInnerName;
        quint32 zipCrc = 0;
        // ok=false 时的原因，给页面区分提示用（HEAD 探活没有 body，靠应答头
        // X-AgentRMC-Error 带回）：file_refused＝文件在、但类型不许下到手机；
        // 留空＝找不到（file_missing）。以前一律当「找不到」，页面只能报
        // 「可能已移动或删除」，而文件其实就在磁盘上（2026-12-12 用户实测）。
        QString error;
    };
    void setInboxFileProvider(std::function<Download(const QJsonObject &meta)> provider);
    // GET /m/file/resolve：链接失效（文件被改名/移动）时的兜底下载。同一 meta，
    // 服务端负责在同一目录里找真实文件；找不到返回 ok=false（页面照报，不假装下成）。
    void setInboxFileResolveProvider(
        std::function<Download(const QJsonObject &meta)> provider);
    // POST /m/action 的处理器（白名单已在服务端验过）：
    // 返回 {"ok":bool,"code":200|400|403|409}，code 直接当 HTTP 状态。
    void setActionHandler(
        std::function<QJsonObject(const QJsonObject &)> handler);
    // 主题素材根目录（ThemeManager::themesRoot()）。
    void setThemeRoot(const QString &root);
    // GET /m/appicon?id= 的 PNG 字节来源（主窗接 AppPage::webIconPng）；空 → 404。
    void setAppIconProvider(
        std::function<QByteArray(const QString &id)> provider);
    // GET /m/agenticon?agent= 的 PNG 来源（主窗接 MainWindow::agentAvatarPng）。
    void setAgentIconProvider(
        std::function<QByteArray(const QString &agent)> provider);
    // 恢复持久化的设备（含 tokenHash）；变化时发 devicesChanged 给主窗落盘。
    void setDevices(const QJsonArray &devices);
    // 配对码有效期；默认 10 分钟，测试可缩短。
    void setPairingTtlMs(qint64 ms) { pairingTtlMs_ = ms; }

    // 生成新配对码（旧的立即作废），返回码本身；主窗拿去画二维码。
    QString beginPairing();
    void endPairing();
    // {active, code, expiresAt}——code 只给桌面 UI 显示，不下发手机。
    QJsonObject pairingInfo() const;
    // 给 UI 的设备列表（不含 tokenHash/deviceIdHash）：
    // [{id,name,ip,pairedAt,lastSeen}]。
    QJsonArray devices() const;
    bool revokeDevice(const QString &id);
    // 清理重复设备：只合并同一 deviceIdHash 或同一有效 tokenHash 的重复记录，
    // 每组保留最近访问（lastSeen 最新，缺失退回 pairedAt）的一条；返回删除数。
    int dedupeDevices();
    // 当前设备列表里按上述口径可清理的重复条数（系统页按钮计数用）。
    int duplicateDeviceCount() const;

    // 本机局域网 IPv4 → http://<ip>:<port>/m/（192.168 段优先，多网卡都列出来）。
    static QStringList lanUrls(quint16 port);
    // 手机可发的动作白名单（桌面专用命令如 lanToggle/sysUpgrade 永不放行）。
    static bool isAllowedAction(const QString &cmd);

signals:
    // 全量设备（含 tokenHash），主窗写进 store 持久化。
    void devicesChanged(const QJsonArray &devices);

private:
    void onConnected();
    void onReadable(QTcpSocket *socket);
    void route(QTcpSocket *socket, const QByteArray &method,
               const QByteArray &path, const QByteArray &query,
               const QList<QByteArray> &headerLines, const QByteArray &body);
    void routePair(QTcpSocket *socket, const QList<QByteArray> &headerLines,
                   const QByteArray &body);
    void routeChunkInit(QTcpSocket *socket, const QList<QByteArray> &headerLines,
                        const QByteArray &query, const QByteArray &body);
    void routeChunkWrite(QTcpSocket *socket, const QList<QByteArray> &headerLines,
                         const QByteArray &query, const QByteArray &body);
    void routeChunkFinish(QTcpSocket *socket, bool done,
                          const QList<QByteArray> &headerLines,
                          const QByteArray &query, const QByteArray &body);
    void routeTheme(QTcpSocket *socket, const QByteArray &path);
    // 返回设备下标；-1 = 未鉴权。顺带更新 lastSeen（落盘节流 30s）。
    int authDevice(const QList<QByteArray> &headerLines);
    void finish(QTcpSocket *socket, const char *status,
                const QByteArray &body = QByteArray(),
                const char *contentType = nullptr,
                const QByteArray &extraHeaders = QByteArray(),
                const char *cacheControl = "no-store");
    // 下载响应的唯一出口：文件名（ASCII 兜底 + RFC 5987 中文）、Content-Type、
    // 长度、attachment、Range 全在这里拼。headOnly=true 只回头不回字节——页面
    // 点下载前先用 HEAD 探活，免得把 404 存成 file.txt。
    // 大文件（filePath 非空）按块边读边发，并按 bytesToWrite 背压；支持单段
    // Range（手机端多连接并行下同一个文件就靠它）。
    void serveDownload(QTcpSocket *socket, const Download &file, bool headOnly,
                       const QByteArray &rangeHeader = QByteArray());
    // 流式发送的续写：socket 写缓冲降到水位以下就再喂一块，直到发完。
    struct StreamSend;
    void pumpDownload(QTcpSocket *socket);
    void dropSocket(QTcpSocket *socket);
    // 连接被回收时的兜底清理（见 live_）。
    void forgetSocket(QTcpSocket *socket);
    // 连接断开后的回收时机（见 handling_）：不是总能在 disconnected 里直接
    // deleteLater——这条连接自己的 readyRead 处理链可能还在栈上。
    void retireSocket(QTcpSocket *socket);
    void flushRetired();
    QString mobileHtml() const;

    QTcpServer *server_ = nullptr;
    // 存活连接登记：onConnected 插入，QObject::destroyed 移除。响应路径上的
    // 入口（finish/serveDownload/pumpDownload）先查这里——有些 provider 回调
    // （主窗派发/上传收尾）内部会跑嵌套事件循环，期间客户端断开、连接被
    // deleteLater 回收，回调返回后继续拿裸指针写 socket 就是访问违例
    // （2026-12-05 22:10 装机版实测崩溃，0xc0000005 落在 QIODevice::write）。
    // 只做指针值比较，不解引用，所以对已析构的地址也是安全的。
    QSet<QTcpSocket *> live_;
    // 请求处理链的在途层数：onReadable → route → provider 的整条调用栈算一层
    // （嵌套循环里又进了别的连接就再加一层）。provider 里的嵌套事件循环会把
    // disconnected → deleteLater **就地执行掉**，而此刻 Qt 自己的 socket 读路径
    // 还在这条连接的 readyRead 发射里没退完——处理函数一返回，Qt 接着对已析构
    // 的对象发下一个信号就崩（2026-12-12 lanweb_test 实测，约 1/5 概率：
    // 访问违例落在 QMetaObject::activate，sender 的连接表是 -1）。live_ 挡得住
    // 我们自己的 finish()/write，挡不住 Qt 栈上的那一帧。所以处理链在途时
    // 断开的连接只登记进 retired_，等最外层处理链退完（handling_ 归零）再
    // deleteLater——那时 Qt 的发射早已退栈。
    int handling_ = 0;
    QSet<QTcpSocket *> retired_;
    QHash<QTcpSocket *, QByteArray> buffers_;
    // 手机浏览器配对/访问排查用的追踪标签（每个连接当前那条请求）。
    // 追踪默认关：见 lanTracePath()（存在 lan-trace.on 或设 AGENTRMC_LAN_TRACE）。
    QHash<QTcpSocket *, QByteArray> traceReq_;
    // 超大 body：先排干再回 413。收缓冲里还压着没读的数据就关连接，Windows
    // 会发 RST 而不是 FIN，客户端连已收到的响应都会丢（lanweb_test 实测）。
    QHash<QTcpSocket *, qint64> drain_;
    std::function<QString()> stateProvider_;
    std::function<QString(const QString &, int, int)> transcriptProvider_;
    std::function<QString()> sessionListProvider_;
    std::function<QString(const QString &, const QString &, int, int)>
        sessionTranscriptProvider_;
    std::function<QJsonObject(const QJsonObject &, const QByteArray &)>
        uploadHandler_;
    std::function<QString(const QJsonObject &, const QString &)>
        uploadTargetProvider_;
    std::function<QJsonObject(const QJsonObject &, const QString &,
                              const QString &)>
        uploadCommitProvider_;
    // 正在流式接收的上传：socket → 已写字节 / 总量 / 临时文件。
    struct StreamUpload {
        QFile *file = nullptr;
        QString tmpPath;
        QString filename;
        QJsonObject meta;
        qint64 total = 0;
        qint64 written = 0;
    };
    QHash<QTcpSocket *, StreamUpload> streams_;
    void streamFeed(QTcpSocket *socket, const QByteArray &chunk);
    void streamAbort(QTcpSocket *socket);
    std::function<ChunkInit(const QJsonObject &, const QString &, qint64)>
        chunkInitProvider_;
    std::function<QJsonObject(const QString &, int, const QByteArray &)>
        chunkWriteProvider_;
    std::function<QJsonObject(const QString &)> chunkDoneProvider_;
    std::function<void(const QString &)> chunkAbortProvider_;
    std::function<QString(const QJsonObject &)> inboxListProvider_;
    std::function<Download(const QJsonObject &)> inboxFileProvider_;
    std::function<Download(const QJsonObject &)> inboxFileResolveProvider_;
    // 正在流式发送的下载：socket → 读文件游标。写缓冲积压到高水位就停，
    // 降到低水位继续，内存只有一块 256KB。
    struct SendState {
        QFile *file = nullptr;
        qint64 offset = 0;
        qint64 remaining = 0;   // 还要发多少实体字节（Range 时小于文件大小）
        bool zipWrap = false;
        QByteArray zipHead;     // 已拼好的 local header（很小）
        QByteArray zipTail;     // 已拼好的 central dir + EOCD（很小）
        bool tailSent = true;   // 非 zip 时恒为 true
    };
    QHash<QTcpSocket *, SendState> sends_;
    std::function<QJsonObject(const QJsonObject &)> actionHandler_;
    QString themeRoot_;
    std::function<QByteArray(const QString &)> appIconProvider_;
    std::function<QByteArray(const QString &)> agentIconProvider_;
    QJsonArray devices_;  // {id,name,tokenHash,deviceIdHash,ip,pairedAt,lastSeen}
    QString pairingCode_;
    QDateTime pairingExpires_;
    qint64 pairingTtlMs_ = 10 * 60 * 1000;
    struct PairFail {
        int count = 0;
        QDateTime lockedUntil;
    };
    QHash<QString, PairFail> pairFails_;
    QDateTime lastPersist_;
};