#include "core/LanWebServer.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QNetworkInterface>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

namespace {

constexpr int kMaxHeaderBytes = 16 * 1024;
constexpr int kMaxBodyBytes = 64 * 1024;
// 整包上传（没有流式 provider 时的兜底路径）会整个读进内存，所以卡在 64MB；
// 真正的大文件走流式（边收边写盘），上限 8GB，内存恒定。
constexpr qint64 kMaxUploadBytes = 64 * 1024 * 1024;
constexpr qint64 kMaxStreamBytes = 8LL * 1024 * 1024 * 1024;
constexpr int kStaleMs = 10000;

int staleMs() {
    bool ok = false;
    const int v = qEnvironmentVariableIntValue("AGENTRMC_LAN_STALE_MS", &ok);
    return ok && v > 0 ? v : kStaleMs;
}
constexpr int kPairFailLimit = 5;
constexpr qint64 kPairLockMs = 15 * 60 * 1000;
constexpr qint64 kPersistThrottleMs = 30 * 1000;
constexpr qint64 kMaxThemeBytes = 32 * 1024 * 1024;

QByteArray randomBytes(int n) {
    QByteArray out(n, '\0');
    auto *rng = QRandomGenerator::system();
    for (int i = 0; i < n; ++i) {
        out[i] = char(rng->bounded(256));
    }
    return out;
}

// —— 手机浏览器排查追踪（2026-11-20）——
// 症状：某台手机的某个浏览器配对失败、红字是「连不上电脑」，而同一台机器用
// Chrome 正常。这种问题远程复现不了，得看服务端到底收到了什么：请求根本没到、
// 到了但被当垃圾（比如浏览器把 http 升级成 https，发来的是 TLS ClientHello）、
// 还是到了也回 200 但被浏览器拒收。
// 开关：存在 <AppData>/lan-trace.on，或环境变量 AGENTRMC_LAN_TRACE=<文件路径>。
// 关着的时候零开销（一次 stat）。
QString lanTracePath() {
    const QByteArray env = qgetenv("AGENTRMC_LAN_TRACE");
    if (!env.isEmpty()) {
        return QString::fromLocal8Bit(env);
    }
    const QString dir =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty()) {
        return QString();
    }
    if (!QFileInfo::exists(dir + QStringLiteral("/lan-trace.on"))) {
        return QString();
    }
    return dir + QStringLiteral("/lan-trace.log");
}

void lanTrace(const QByteArray &line) {
    const QString path = lanTracePath();
    if (path.isEmpty() || line.isEmpty()) {
        return;
    }
    // 别把盘写满：超过 256KB 从空文件重来（只留最近一段现场）。
    const QFileInfo fi(path);
    if (fi.exists() && fi.size() > 256 * 1024) {
        QFile::remove(path);
    }
    QFile f(path);
    if (!f.open(QIODevice::Append)) {
        return;
    }
    f.write(QDateTime::currentDateTime().toString("HH:mm:ss.zzz").toUtf8());
    f.write(" ");
    f.write(line);
    f.write("\n");
}

// 配对助记词表：2048 个常用双字词（qrc，rc_probe/gen_pair_wordlist.py 生成）。
// 2048=2^11，12 词≈132-bit 熵。读一次缓存；读不到回退空表（生成退回 hex）。
const QStringList &pairWordList() {
    static QStringList words = [] {
        QFile f(QStringLiteral(":/pair_words_zh.txt"));
        QStringList list;
        if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            const QStringList lines =
                QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
            for (const QString &line : lines) {
                const QString w = line.trimmed();
                if (!w.isEmpty()) {
                    list << w;
                }
            }
        }
        return list;
    }();
    return words;
}

// 6 个随机词，空格分隔；词表缺失时退回 32 位 hex（配对绝不能因词表坏掉）。
// 6 词×11bit=66bit，配合「每 IP 5 次失败锁 15 分钟 + 10 分钟时效」的在线防爆破，
// 局域网配对足够安全；用户裁决 6 词（12 词太长，2026-11-14）。
QString makePairCode() {
    const QStringList &words = pairWordList();
    if (words.size() < 2048) {
        return QString::fromLatin1(randomBytes(16).toHex());
    }
    auto *rng = QRandomGenerator::system();
    QStringList picked;
    for (int i = 0; i < 6; ++i) {
        picked << words.at(rng->bounded(2048));
    }
    return picked.join(QLatin1Char(' '));
}

// 配对码归一化：去掉所有空白、转小写。汉字无大小写、词间空格可有可无
// （手机上可能连着打「中国国家…」），hex 回退码也兼容。不降低熵：词序仍须一致。
QString normalizePairCode(const QString &raw) {
    QString s = raw;
    s.remove(QRegularExpression(QStringLiteral("\\s+")));
    return s.toLower();
}

// 令牌/配对码比较：长度不是秘密（都是定长 hex），内容逐字节累积异或，
// 不提前返回，避免按响应时间猜前缀。
bool constantTimeEqual(const QByteArray &a, const QByteArray &b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (int i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^
                static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

QByteArray headerValue(const QList<QByteArray> &lines, const QByteArray &name) {
    for (const QByteArray &line : lines) {
        const int colon = line.indexOf(':');
        if (colon <= 0) {
            continue;
        }
        if (line.left(colon).trimmed().toLower() == name) {
            return line.mid(colon + 1).trimmed();
        }
    }
    return QByteArray();
}

QByteArray cookieValue(const QList<QByteArray> &lines, const QByteArray &name) {
    const QByteArray cookie = headerValue(lines, "cookie");
    const QList<QByteArray> parts = cookie.split(';');
    const QByteArray prefix = name + '=';
    for (const QByteArray &part : parts) {
        const QByteArray p = part.trimmed();
        if (p.startsWith(prefix)) {
            return p.mid(prefix.size());
        }
    }
    return QByteArray();
}

QByteArray cookieToken(const QList<QByteArray> &lines) {
    return cookieValue(lines, "armc_dev");
}

// CSRF 闸：POST 必须带自定义头。跨站表单带不上自定义头；跨站 fetch 带自定义头
// 会触发预检，而这个服务不开 CORS（OPTIONS 一律 404），预检过不去。
bool hasCsrfHeader(const QList<QByteArray> &lines) {
    return !headerValue(lines, "x-requested-with").isEmpty() ||
           !headerValue(lines, "x-agentrmc-token").isEmpty();
}

QString isoNow() {
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
}

QString normalizedIp(const QString &raw) {
    QString ip = raw.trimmed();
    if (ip.startsWith(QStringLiteral("::ffff:"))) {
        ip = ip.mid(7);
    }
    return ip;
}

// 设备记录的「最近有效时间」：优先 lastSeen，缺失时退回 pairedAt。
QDateTime deviceTime(const QJsonObject &device) {
    const auto parse = [](const QString &raw) {
        QDateTime t = QDateTime::fromString(raw, Qt::ISODateWithMs);
        if (!t.isValid()) {
            t = QDateTime::fromString(raw, Qt::ISODate);
        }
        return t;
    };
    QDateTime seen =
        parse(device.value(QStringLiteral("lastSeen")).toString());
    if (!seen.isValid()) {
        seen = parse(device.value(QStringLiteral("pairedAt")).toString());
    }
    if (!seen.isValid()) {
        seen = QDateTime::fromSecsSinceEpoch(0, Qt::UTC);
    }
    return seen;
}

// 只合并「同一 deviceIdHash」或「同一有效 tokenHash」的重复记录（两者可传递），
// 每组保留最近有效的一条；名字/IP 相同一律不算重复——共用出口 IP 的不同手机
// 必须各自独立。返回删除条数，keptOut 非空时写入去重后的数组。
int pruneDuplicateDevices(const QJsonArray &devices, QJsonArray *keptOut) {
    const int n = devices.size();
    QList<int> parent;
    parent.reserve(n);
    for (int i = 0; i < n; ++i) {
        parent.append(i);
    }
    const auto findRoot = [&parent](int x) {
        while (parent.at(x) != x) {
            const int p = parent.at(x);
            parent[x] = parent.at(p);
            x = parent.at(x);
        }
        return x;
    };
    const auto unite = [&parent, &findRoot](int a, int b) {
        a = findRoot(a);
        b = findRoot(b);
        if (a != b) {
            parent[b] = a;
        }
    };
    QHash<QString, int> firstByDeviceId;
    QHash<QString, int> firstByToken;
    for (int i = 0; i < n; ++i) {
        const QJsonObject device = devices.at(i).toObject();
        const QString deviceIdHash =
            device.value(QStringLiteral("deviceIdHash")).toString();
        if (!deviceIdHash.isEmpty()) {
            const auto it = firstByDeviceId.constFind(deviceIdHash);
            if (it == firstByDeviceId.constEnd()) {
                firstByDeviceId.insert(deviceIdHash, i);
            } else {
                unite(i, it.value());
            }
        }
        const QString tokenHash =
            device.value(QStringLiteral("tokenHash")).toString();
        if (!tokenHash.isEmpty()) {
            const auto it = firstByToken.constFind(tokenHash);
            if (it == firstByToken.constEnd()) {
                firstByToken.insert(tokenHash, i);
            } else {
                unite(i, it.value());
            }
        }
    }
    QHash<int, int> winner;
    for (int i = 0; i < n; ++i) {
        const int root = findRoot(i);
        const auto it = winner.constFind(root);
        if (it == winner.constEnd()) {
            winner.insert(root, i);
            continue;
        }
        const QJsonObject current = devices.at(i).toObject();
        const QJsonObject best = devices.at(it.value()).toObject();
        if (deviceTime(current) > deviceTime(best)) {
            winner[root] = i;
        }
    }
    QJsonArray kept;
    int removed = 0;
    for (int i = 0; i < n; ++i) {
        if (winner.value(findRoot(i)) == i) {
            kept.append(devices.at(i));
        } else {
            ++removed;
        }
    }
    if (keptOut != nullptr) {
        *keptOut = kept;
    }
    return removed;
}

QString deviceIdentityHash(const QString &raw) {
    const QString id = raw.trimmed().toCaseFolded().left(128);
    if (id.isEmpty()) {
        return QString();
    }
    return QString::fromLatin1(
        QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256)
            .toHex());
}

// 上传/列目录/下载共用的定位字段（?id=&session=&project=&name=），
// 一律 percent 解码。白名单之外的键直接丢，不往下游传。
QJsonObject queryMeta(const QByteArray &query) {
    QJsonObject meta;
    const QList<QByteArray> pairs = query.split('&');
    for (const QByteArray &pair : pairs) {
        const int eq = pair.indexOf('=');
        if (eq <= 0) {
            continue;
        }
        const QString key = QString::fromUtf8(pair.left(eq));
        // abs：项目外绝对路径（scope=abs 下载用）。漏了它参数会被静默丢掉，
        // 下载退回 404，Chrome 只能存成 file.txt（2026-11-20 用户实测）。
        if (key == QLatin1String("id") || key == QLatin1String("session")
            || key == QLatin1String("project") || key == QLatin1String("exe")
            || key == QLatin1String("name") || key == QLatin1String("scope")
            || key == QLatin1String("rel") || key == QLatin1String("abs")) {
            meta.insert(key, QUrl::fromPercentEncoding(pair.mid(eq + 1)));
        }
    }
    return meta;
}

// 单键取值：分片路由要 upload/index 这种不在 queryMeta 白名单里的键。
QString queryValue(const QByteArray &query, const char *key) {
    const QList<QByteArray> pairs = query.split('&');
    for (const QByteArray &pair : pairs) {
        const int eq = pair.indexOf('=');
        if (eq <= 0 || pair.left(eq) != key) {
            continue;
        }
        return QUrl::fromPercentEncoding(pair.mid(eq + 1));
    }
    return QString();
}

}  // namespace

LanWebServer::LanWebServer(QObject *parent) : QObject(parent) {}

bool LanWebServer::start(quint16 port) {
    if (server_ != nullptr) {
        return true;
    }
    server_ = new QTcpServer(this);
    connect(server_, &QTcpServer::newConnection, this,
            &LanWebServer::onConnected);
    // 与桥（回环）不同，这个口就是要给局域网手机用的；默认关闭由主窗把关。
    if (!server_->listen(QHostAddress::AnyIPv4, port)) {
        qWarning().noquote() << "[lanweb] 监听失败（" << server_->errorString()
                             << "），手机访问不可用";
        delete server_;
        server_ = nullptr;
        return false;
    }
    return true;
}

void LanWebServer::stop() {
    if (server_ == nullptr) {
        return;
    }
    server_->close();
    // 用存活登记表遍历：buffers_/sends_ 里可能残留已回收连接的地址，照 keys()
    // 去 abort 会踩野指针。abort 同步发 disconnected，清理走各自的 lambda。
    const QList<QTcpSocket *> sockets = live_.values();
    for (QTcpSocket *socket : sockets) {
        socket->abort();
    }
    // disconnected 之后还剩个别情况（对端早断、信号没走完），这里统一兜底：
    // sends_ 以前压根没在 stop 里清过，socket 被 server_ 连带删掉后 SendState
    // 和它那个 QFile 一起漏了。
    for (auto it = sends_.begin(); it != sends_.end(); ++it) {
        if (it->file != nullptr) {
            it->file->close();
            delete it->file;
        }
    }
    sends_.clear();
    buffers_.clear();
    drain_.clear();
    traceReq_.clear();
    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
        if (it->file != nullptr) {
            it->file->close();
            delete it->file;
        }
        QFile::remove(it->tmpPath);
    }
    streams_.clear();
    live_.clear();
    // 没来得及回收的连接会跟着 server_ 一起析构（它们是它的子对象），
    // retired_ 里留着的只能是野指针。
    retired_.clear();
    server_->deleteLater();
    server_ = nullptr;
}

quint16 LanWebServer::port() const {
    return server_ != nullptr ? server_->serverPort() : 0;
}

void LanWebServer::setStateProvider(std::function<QString()> provider) {
    stateProvider_ = std::move(provider);
}

void LanWebServer::setTranscriptProvider(
    std::function<QString(const QString &, int, int)> provider) {
    transcriptProvider_ = std::move(provider);
}

void LanWebServer::setSessionListProvider(std::function<QString()> provider) {
    sessionListProvider_ = std::move(provider);
}

void LanWebServer::setSessionTranscriptProvider(
    std::function<QString(const QString &, const QString &, int, int)> provider) {
    sessionTranscriptProvider_ = std::move(provider);
}

void LanWebServer::setActionHandler(
    std::function<QJsonObject(const QJsonObject &)> handler) {
    actionHandler_ = std::move(handler);
}

void LanWebServer::setThemeRoot(const QString &root) {
    themeRoot_ = root;
}

void LanWebServer::setAppIconProvider(
    std::function<QByteArray(const QString &id)> provider) {
    appIconProvider_ = std::move(provider);
}

void LanWebServer::setAgentIconProvider(
    std::function<QByteArray(const QString &agent)> provider) {
    agentIconProvider_ = std::move(provider);
}

void LanWebServer::setUploadHandler(
    std::function<QJsonObject(const QJsonObject &, const QByteArray &)> handler) {
    uploadHandler_ = std::move(handler);
}

void LanWebServer::setChunkUploadProviders(
    std::function<ChunkInit(const QJsonObject &, const QString &, qint64)> init,
    std::function<QJsonObject(const QString &, int, const QByteArray &)> chunk,
    std::function<QJsonObject(const QString &)> done,
    std::function<void(const QString &)> abortFn) {
    chunkInitProvider_ = std::move(init);
    chunkWriteProvider_ = std::move(chunk);
    chunkDoneProvider_ = std::move(done);
    chunkAbortProvider_ = std::move(abortFn);
}

void LanWebServer::setUploadStreamProviders(
    std::function<QString(const QJsonObject &, const QString &)> target,
    std::function<QJsonObject(const QJsonObject &, const QString &,
                              const QString &)> commit) {
    uploadTargetProvider_ = std::move(target);
    uploadCommitProvider_ = std::move(commit);
}

void LanWebServer::setInboxListProvider(
    std::function<QString(const QJsonObject &)> provider) {
    inboxListProvider_ = std::move(provider);
}

void LanWebServer::setInboxFileProvider(
    std::function<Download(const QJsonObject &)> provider) {
    inboxFileProvider_ = std::move(provider);
}

void LanWebServer::setInboxFileResolveProvider(
    std::function<Download(const QJsonObject &)> provider) {
    inboxFileResolveProvider_ = std::move(provider);
}

void LanWebServer::setDevices(const QJsonArray &devices) {
    devices_ = devices;  // 恢复持久化数据，不回发 devicesChanged
}

QString LanWebServer::beginPairing() {
    pairingCode_ = makePairCode();
    pairingExpires_ = QDateTime::currentDateTimeUtc().addMSecs(pairingTtlMs_);
    return pairingCode_;
}

void LanWebServer::endPairing() {
    pairingCode_.clear();
    pairingExpires_ = QDateTime();
}

QJsonObject LanWebServer::pairingInfo() const {
    const bool active =
        !pairingCode_.isEmpty() &&
        QDateTime::currentDateTimeUtc() < pairingExpires_;
    return QJsonObject{
        {QStringLiteral("active"), active},
        {QStringLiteral("code"), active ? pairingCode_ : QString()},
        {QStringLiteral("expiresAt"),
         active ? pairingExpires_.toString(Qt::ISODate) : QString()},
    };
}

QJsonArray LanWebServer::devices() const {
    QJsonArray out;
    for (const QJsonValue &value : devices_) {
        QJsonObject device = value.toObject();
        // tokenHash / deviceIdHash 只留在服务端，UI 只拿展示字段。
        device.remove(QStringLiteral("tokenHash"));
        device.remove(QStringLiteral("deviceIdHash"));
        out.append(device);
    }
    return out;
}

bool LanWebServer::revokeDevice(const QString &id) {
    for (int i = 0; i < devices_.size(); ++i) {
        if (devices_.at(i).toObject().value(QStringLiteral("id")).toString() ==
            id) {
            devices_.removeAt(i);
            emit devicesChanged(devices_);
            return true;
        }
    }
    return false;
}

int LanWebServer::duplicateDeviceCount() const {
    return pruneDuplicateDevices(devices_, nullptr);
}

int LanWebServer::dedupeDevices() {
    QJsonArray kept;
    const int removed = pruneDuplicateDevices(devices_, &kept);
    if (removed > 0) {
        devices_ = kept;
        emit devicesChanged(devices_);
    }
    return removed;
}

bool LanWebServer::isAllowedAction(const QString &cmd) {
    // 白名单制：手机上点了会在 PC 弹 Qt 对话框或改本机配置的命令一律不进。
    // tts 会弹 TtsSettingsDialog，readLast 只是让 PC 念最近转写，可以进。
    // 应用页（手机第三个页签）：点卡启动 + 添加/移除自定义/隐藏内置/恢复默认/
    // 重新扫描/挑来源目录都走 handleAppAction 的纯数据接口，不弹 Qt 对话框，
    // 可以进；appVoice / appSystem 两个开关是电脑端应用页的东西，手机端不画
    // （用户 2026-11-25 定）仍不进；appPickFile 会在 PC 弹系统选文件框，绝不进。
    // agentHide / agentRestore：派发页移除/恢复已卸载 Agent，纯改 ui 配置，
    // 不删会话、不弹对话框，可以进。
    return cmd == QStringLiteral("ack") || cmd == QStringLiteral("dispatch") ||
           cmd == QStringLiteral("dispatchSession") ||
           cmd == QStringLiteral("agentHide") ||
           cmd == QStringLiteral("agentRestore") ||
           cmd == QStringLiteral("setScheme") ||
           cmd == QStringLiteral("hostTask") ||
           cmd == QStringLiteral("control") ||
           cmd == QStringLiteral("switchModel") ||
           cmd == QStringLiteral("answer") ||
           cmd == QStringLiteral("open") ||
           cmd == QStringLiteral("raiseZcode") ||
           cmd == QStringLiteral("restartZcode") ||
           cmd == QStringLiteral("readLast") ||
           cmd == QStringLiteral("appOpen") ||
           cmd == QStringLiteral("appAdd") ||
           cmd == QStringLiteral("appRemove") ||
           cmd == QStringLiteral("appHide") ||
           cmd == QStringLiteral("appRestore") ||
           cmd == QStringLiteral("appRescan") ||
           cmd == QStringLiteral("appSources");
}

QStringList LanWebServer::lanUrls(quint16 port) {
    QStringList preferred;  // 192.168 段（家用路由最常见）
    QStringList privateNet; // 10 / 172.16-31
    QStringList others;
    const QList<QNetworkInterface> interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &iface : interfaces) {
        const QNetworkInterface::InterfaceFlags flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) ||
            !(flags & QNetworkInterface::IsRunning) ||
            (flags & QNetworkInterface::IsLoopBack)) {
            continue;
        }
        const QList<QNetworkAddressEntry> entries = iface.addressEntries();
        for (const QNetworkAddressEntry &entry : entries) {
            const QHostAddress addr = entry.ip();
            if (addr.protocol() != QAbstractSocket::IPv4Protocol ||
                addr.isLoopback()) {
                continue;
            }
            const QString ip = addr.toString();
            const QString url =
                QStringLiteral("http://%1:%2/m/").arg(ip).arg(port);
            if (ip.startsWith(QStringLiteral("192.168."))) {
                preferred << url;
            } else if (ip.startsWith(QStringLiteral("10."))) {
                privateNet << url;
            } else if (ip.startsWith(QStringLiteral("172."))) {
                const int second = ip.section('.', 1, 1).toInt();
                (second >= 16 && second <= 31 ? privateNet : others) << url;
            } else {
                others << url;
            }
        }
    }
    QStringList out;
    for (const QStringList &group : {preferred, privateNet, others}) {
        for (const QString &url : group) {
            if (!out.contains(url)) {
                out.append(url);
            }
        }
    }
    return out;
}

void LanWebServer::onConnected() {
    while (server_->hasPendingConnections()) {
        auto *socket = server_->nextPendingConnection();
        // 收发缓冲放大到 1MB：默认值（约 64KB）在千兆/WiFi6 局域网上会成为
        // 单流吞吐的天花板——一个 RTT 只能推进一个窗口。局域 RTT 低，但
        // 大缓冲能吃掉调度抖动。下载侧另有 16MB 的应用层水位（pumpDownload），
        // 所以这里保持 1MB 足够，不必再放大（放太大会拖慢小响应的收尾）。
        socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption,
                                1024 * 1024);
        socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption,
                                1024 * 1024);
        live_.insert(socket);
        buffers_.insert(socket, QByteArray{});
        // 兜底：disconnected 不是唯一的回收路径——server_->deleteLater()（stop）
        // 会连带删掉所有子 socket，那条路不发 disconnected，容器里的裸指针和
        // SendState/StreamUpload 里的 QFile 就都漏了。destroyed 一定发。
        connect(socket, &QObject::destroyed, this,
                [this, socket] { forgetSocket(socket); });
        // 断连清理与 destroyed 兜底合并到 forgetSocket（幂等）；回收时机交给
        // retireSocket（不直接 deleteLater，原因见 handling_）。
        connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
            forgetSocket(socket);
            retireSocket(socket);
        });
        connect(socket, &QTcpSocket::readyRead, this,
                [this, socket] { onReadable(socket); });
        // 流式下载：写缓冲降到低水位就继续喂块（背压）。
        connect(socket, &QTcpSocket::bytesWritten, this,
                [this, socket](qint64) {
                    if (sends_.contains(socket) &&
                        socket->bytesToWrite() < 1024 * 1024) {
                        pumpDownload(socket);
                    }
                });
        // 半截请求挂着不走：超时清掉（与桥同参数）。排干中的也算。
        // 注意 buffers_ 在收全请求、进入 route 之前就摘掉（见 onReadable），
        // 不然 provider 跑嵌套事件循环时（宿主冷启动）会把在途请求当半截掐掉。
        QTimer::singleShot(staleMs(), socket, [this, socket] {
            if (buffers_.contains(socket) || drain_.contains(socket)) {
                dropSocket(socket);
            }
        });
    }
}

// 把收到的字节写进临时文件；收满 Content-Length 后交给 commit 收尾。
// 中途写盘失败 / 断连都会清掉 .part，不留半成品。
void LanWebServer::streamFeed(QTcpSocket *socket, const QByteArray &chunk) {
    auto it = streams_.find(socket);
    if (it == streams_.end() || it->file == nullptr) {
        return;
    }
    StreamUpload &st = *it;
    if (!chunk.isEmpty()) {
        const qint64 left = st.total - st.written;
        const QByteArray part =
            chunk.size() > left ? chunk.left(static_cast<int>(left)) : chunk;
        if (st.file->write(part) != part.size()) {
            streamAbort(socket);
            finish(socket, "500 Internal Server Error");
            return;
        }
        st.written += part.size();
    }
    if (st.written < st.total) {
        return;  // 还没收满，等下一段
    }
    st.file->close();
    const QJsonObject result =
        uploadCommitProvider_(st.meta, st.tmpPath, st.filename);
    const QString tmp = st.tmpPath;
    delete st.file;
    streams_.remove(socket);
    if (!result.value(QStringLiteral("ok")).toBool()) {
        QFile::remove(tmp);  // 收尾失败别把半成品留在 inbox 里
        finish(socket, "500 Internal Server Error",
               QJsonDocument(result).toJson(QJsonDocument::Compact),
               "application/json");
        return;
    }
    finish(socket, "200 OK",
           QJsonDocument(result).toJson(QJsonDocument::Compact),
           "application/json");
}

void LanWebServer::streamAbort(QTcpSocket *socket) {
    auto it = streams_.find(socket);
    if (it == streams_.end()) {
        return;
    }
    if (it->file != nullptr) {
        it->file->close();
        delete it->file;
    }
    QFile::remove(it->tmpPath);
    streams_.remove(socket);
}

void LanWebServer::onReadable(QTcpSocket *socket) {
    if (!live_.contains(socket)) {
        return;
    }
    // 这条处理链（route → provider，provider 里可能有嵌套事件循环）在途期间
    // 断开的连接一律延后回收，见 handling_。RAII：下面的 early return 很多。
    ++handling_;
    struct Release {
        LanWebServer *self;
        ~Release() {
            if (--self->handling_ == 0) {
                self->flushRetired();
            }
        }
    } release{this};
    // 流式下载在途：这条连接已经不再期待请求体，来什么读什么丢掉，别把
    // buffers_ 又建回来（否则会被当成半截请求，10s 后被 dropSocket 掐掉）。
    if (sends_.contains(socket)) {
        socket->readAll();
        return;
    }
    // 流式上传在途：数据直接喂给文件，不进 buffers_（内存恒定）。
    if (streams_.contains(socket)) {
        streamFeed(socket, socket->readAll());
        return;
    }
    if (drain_.contains(socket)) {
        const QByteArray chunk = socket->readAll();
        drain_[socket] -= chunk.size();
        if (drain_[socket] <= 0) {
            drain_.remove(socket);
            finish(socket, "413 Payload Too Large");
        }
        return;
    }
    QByteArray &buffer = buffers_[socket];
    buffer.append(socket->readAll());
    const int headerEnd = buffer.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        // 追踪：一个连接收到了字节却迟迟凑不出请求头——最常见的就是浏览器把
        // http 请求升级成 https（TLS ClientHello 里没有 \r\n\r\n），记下头几个
        // 字节就能一眼认出来。
        if (!traceReq_.contains(socket) && buffer.size() >= 8 &&
            !lanTracePath().isEmpty()) {
            QByteArray head = buffer.left(16).toHex(' ');
            traceReq_.insert(socket, QByteArray());
            lanTrace("RAW " + socket->peerAddress().toString().toUtf8() +
                     " bytes=" + QByteArray::number(buffer.size()) +
                     " hex=" + head);
        }
        if (buffer.size() > kMaxHeaderBytes) {
            finish(socket, "413 Payload Too Large");
        }
        return;
    }
    const QByteArray head = buffer.left(headerEnd);
    const QList<QByteArray> headerLines = head.split('\n');
    const QByteArray requestLine = headerLines.value(0).trimmed();
    const QList<QByteArray> parts = requestLine.split(' ');
    if (parts.size() < 2) {
        finish(socket, "400 Bad Request");
        return;
    }
    const QByteArray method = parts.at(0);
    QByteArray path = parts.at(1);
    // 追踪：一条请求 = 一行；UA 决定是哪个浏览器，Origin 用来判它认的源是谁
    // （被代理/加速改写过的页面，Origin 会和 Host 对不上，正好解释 fetch 失败）。
    // path 记到 300 字符：下载链接的 rel/abs 参数动辄上百字符，截 80 就永远
    // 看不到「到底请求了哪个文件」（2026-11-21 排查产物 404 就卡在这）。
    if (!lanTracePath().isEmpty()) {
        const QByteArray ua = headerValue(headerLines, "user-agent").left(140);
        const QByteArray origin = headerValue(headerLines, "origin");
        const QByteArray host = headerValue(headerLines, "host");
        const QByteArray referer = headerValue(headerLines, "referer").left(90);
        traceReq_.insert(
            socket, method + " " + path.left(300) + " host=" + host +
                        " origin=" + origin + " ref=" + referer +
                        " ua=" + ua);
        lanTrace("REQ " + socket->peerAddress().toString().toUtf8() + " " +
                 traceReq_.value(socket));
    }
    QByteArray query;
    const int queryAt = path.indexOf('?');
    if (queryAt >= 0) {
        query = path.mid(queryAt + 1);
        path = path.left(queryAt);
    }

    if (method == "POST" || method == "PUT") {
        // qint64：流式上传不限大小后，>2GB 用 int 会溢出成负数。
        qint64 contentLength = -1;
        const QByteArray lengthText = headerValue(headerLines, "content-length");
        if (!lengthText.isEmpty()) {
            contentLength = lengthText.toLongLong();
        }
        if (contentLength < 0) {
            finish(socket, "400 Bad Request");
            return;
        }
        // 流式上传：/m/upload 且配了 target+commit，就边收边写盘。大文件不再
        // 整个读进内存——内存只有一次 socket 读取的几十 KB，大小只受磁盘限制。
        if (path == "/m/upload" && uploadTargetProvider_ && uploadCommitProvider_) {
            QJsonObject meta = queryMeta(query);
            const QString rawName = QUrl::fromPercentEncoding(
                headerValue(headerLines, "x-agentrmc-filename"));
            meta.insert(QStringLiteral("filename"), rawName);
            const QString tmp = uploadTargetProvider_(meta, rawName);
            if (tmp.isEmpty()) {
                buffers_.remove(socket);
                finish(socket, "400 Bad Request");
                return;
            }
            auto *file = new QFile(tmp);
            if (!file->open(QIODevice::WriteOnly)) {
                delete file;
                buffers_.remove(socket);
                finish(socket, "500 Internal Server Error");
                return;
            }
            // header 之后已经收到的那截先落进文件，剩下的等后续 readyRead。
            const QByteArray head = buffer.mid(headerEnd + 4);
            buffers_.remove(socket);
            StreamUpload st;
            st.file = file;
            st.tmpPath = tmp;
            st.filename = rawName;
            st.meta = meta;
            st.total = contentLength;
            st.written = 0;
            streams_.insert(socket, st);
            streamFeed(socket, head);
            return;
        }
        // body 上限按路由分档：
        //   整包 /m/upload  + 流式 provider → 8GB（内存不随大小涨）
        //   整包 /m/upload  无 provider     → 64MB 兜底
        //   分片 /m/upload/chunk            → 16MB（一片 8MB + 余量）
        //   其余                            → 64KB
        const bool streaming =
            path == "/m/upload" && uploadTargetProvider_ && uploadCommitProvider_;
        qint64 bodyLimit = kMaxBodyBytes;
        if (streaming) {
            bodyLimit = kMaxStreamBytes;
        } else if (path == "/m/upload") {
            bodyLimit = kMaxUploadBytes;
        } else if (path == "/m/upload/chunk") {
            bodyLimit = 16 * 1024 * 1024;
        }
        if (contentLength > bodyLimit) {
            // 排干再回 413（见 drain_ 注释）。声称超过 1MB 的 body 不陪跑：
            // 直接断开，这种客户端不是浏览器就是攻击。
            constexpr qint64 kDrainCap = 1024 * 1024;
            const QByteArray body = buffer.mid(headerEnd + 4);
            buffers_.remove(socket);
            if (contentLength > kDrainCap) {
                dropSocket(socket);
                return;
            }
            const qint64 remaining = contentLength - body.size();
            if (remaining <= 0) {
                finish(socket, "413 Payload Too Large");
            } else {
                drain_.insert(socket, remaining);
            }
            return;
        }
        const QByteArray body = buffer.mid(headerEnd + 4);
        if (body.size() < contentLength) {
            return;  // 还没收全，等下一段
        }
        // 请求已经收全：进入 route 前从「半截请求」账上摘掉。provider 里会跑
        // 嵌套事件循环（主窗派发等宿主冷启动，最长十几秒），还留在 buffers_
        // 里就会被 10s 的半截超时误杀 —— 手机侧只看到 HTTP 0（2026-12-26）。
        buffers_.remove(socket);
        route(socket, method, path, query, headerLines,
              body.left(static_cast<int>(contentLength)));
        return;
    }
    // HEAD 与 GET 同路由、不带 body：下载前探活用（见 /m/file 的 serveDownload）。
    if (method == "GET" || method == "HEAD") {
        buffers_.remove(socket);  // 同上：已交给 route 的请求不算半截
        route(socket, method, path, query, headerLines, QByteArray());
        return;
    }
    // OPTIONS 也落这里：不开 CORS，预检一律 404。
    finish(socket, "404 Not Found");
}

// 分片上传①：建会话。body 是 JSON（{session,project,name,size}），回
// {ok,uploadId,chunkSize,chunks}。前端据此切片并发 PUT。
void LanWebServer::routeChunkInit(QTcpSocket *socket,
                                  const QList<QByteArray> &headerLines,
                                  const QByteArray &query,
                                  const QByteArray &body) {
    if (!hasCsrfHeader(headerLines)) {
        finish(socket, "403 Forbidden");
        return;
    }
    if (authDevice(headerLines) < 0) {
        finish(socket, "401 Unauthorized");
        return;
    }
    if (!chunkInitProvider_) {
        finish(socket, "501 Not Implemented");
        return;
    }
    QJsonObject meta = queryMeta(query);
    const QJsonObject req = QJsonDocument::fromJson(body).object();
    for (auto it = req.begin(); it != req.end(); ++it) {
        meta.insert(it.key(), it.value());
    }
    const QString name = req.value(QStringLiteral("name")).toString();
    const qint64 size =
        static_cast<qint64>(req.value(QStringLiteral("size")).toDouble());
    const ChunkInit init = chunkInitProvider_(meta, name, size);
    QJsonObject out{{QStringLiteral("ok"), init.ok},
                    {QStringLiteral("chunkSize"), init.chunkSize},
                    {QStringLiteral("chunks"), init.chunks},
                    {QStringLiteral("received"), init.received}};
    if (init.ok) {
        out.insert(QStringLiteral("uploadId"), init.uploadId);
    } else {
        out.insert(QStringLiteral("error"), init.error);
    }
    finish(socket, init.ok ? "200 OK" : "400 Bad Request",
           QJsonDocument(out).toJson(QJsonDocument::Compact), "application/json");
}

void LanWebServer::routeChunkWrite(QTcpSocket *socket,
                                   const QList<QByteArray> &headerLines,
                                   const QByteArray &query,
                                   const QByteArray &body) {
    if (!hasCsrfHeader(headerLines)) {
        finish(socket, "403 Forbidden");
        return;
    }
    if (authDevice(headerLines) < 0) {
        finish(socket, "401 Unauthorized");
        return;
    }
    if (!chunkWriteProvider_) {
        finish(socket, "501 Not Implemented");
        return;
    }
    const QString uploadId = queryValue(query, "upload");
    const int index = queryValue(query, "index").toInt();
    if (uploadId.isEmpty() || index < 0) {
        finish(socket, "400 Bad Request");
        return;
    }
    const QJsonObject out = chunkWriteProvider_(uploadId, index, body);
    finish(socket, out.value(QStringLiteral("ok")).toBool() ? "200 OK"
                                                            : "400 Bad Request",
           QJsonDocument(out).toJson(QJsonDocument::Compact), "application/json");
}

// 分片上传③：合并 + ④：放弃。都只带 uploadId。
void LanWebServer::routeChunkFinish(QTcpSocket *socket, bool done,
                                    const QList<QByteArray> &headerLines,
                                    const QByteArray &query,
                                    const QByteArray &body) {
    if (!hasCsrfHeader(headerLines)) {
        finish(socket, "403 Forbidden");
        return;
    }
    if (authDevice(headerLines) < 0) {
        finish(socket, "401 Unauthorized");
        return;
    }
    const QJsonObject req = QJsonDocument::fromJson(body).object();
    QString uploadId = queryValue(query, "upload");
    if (uploadId.isEmpty()) {
        uploadId = req.value(QStringLiteral("uploadId")).toString();
    }
    if (uploadId.isEmpty()) {
        finish(socket, "400 Bad Request");
        return;
    }
    if (!done) {
        if (chunkAbortProvider_) {
            chunkAbortProvider_(uploadId);
        }
        finish(socket, "200 OK",
               QJsonDocument(QJsonObject{{QStringLiteral("ok"), true}})
                   .toJson(QJsonDocument::Compact),
               "application/json");
        return;
    }
    if (!chunkDoneProvider_) {
        finish(socket, "501 Not Implemented");
        return;
    }
    const QJsonObject out = chunkDoneProvider_(uploadId);
    finish(socket, out.value(QStringLiteral("ok")).toBool() ? "200 OK"
                                                            : "400 Bad Request",
           QJsonDocument(out).toJson(QJsonDocument::Compact), "application/json");
}

void LanWebServer::route(QTcpSocket *socket, const QByteArray &method,
                         const QByteArray &path, const QByteArray &query,
                         const QList<QByteArray> &headerLines,
                         const QByteArray &body) {
    // Origin 存在时必须与 Host 同源（浏览器跨站请求的第一道闸）。
    const QByteArray origin = headerValue(headerLines, "origin");
    if (!origin.isEmpty()) {
        const QByteArray host = headerValue(headerLines, "host");
        if (origin != "http://" + host && origin != "https://" + host) {
            finish(socket, "403 Forbidden");
            return;
        }
    }
    if (path == "/m" && method == "GET") {
        finish(socket, "301 Moved Permanently", QByteArray(), nullptr,
               "Location: /m/\r\n");
        return;
    }
    if ((path == "/m/" || path == "/m/index.html") && method == "GET") {
        // 静态页免鉴权：里面没有任何数据，数据全走要令牌的 /m/state。
        finish(socket, "200 OK", mobileHtml().toUtf8(),
               "text/html; charset=utf-8", QByteArray(),
               "no-store, must-revalidate");
        return;
    }
    if (path == "/m/pair" && method == "POST") {
        routePair(socket, headerLines, body);
        return;
    }
    if (path == "/m/state" && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const QString state =
            stateProvider_ ? stateProvider_() : QStringLiteral("{}");
        finish(socket, "200 OK", state.toUtf8(), "application/json");
        return;
    }
    if (path == "/m/sessions" && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const QString list =
            sessionListProvider_ ? sessionListProvider_() : QStringLiteral("{}");
        finish(socket, "200 OK", list.toUtf8(), "application/json");
        return;
    }
    if (path == "/m/session" && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        QString exe, session;
        int offset = 0, limit = 50;
        const QList<QByteArray> pairs = query.split('&');
        for (const QByteArray &pair : pairs) {
            const int eq = pair.indexOf('=');
            if (eq <= 0) {
                continue;
            }
            const QByteArray key = pair.left(eq);
            const QByteArray value =
                QByteArray::fromPercentEncoding(pair.mid(eq + 1));
            if (key == "exe") {
                exe = QString::fromUtf8(value);
            } else if (key == "session") {
                session = QString::fromUtf8(value);
            } else if (key == "offset") {
                offset = qMax(0, value.toInt());
            } else if (key == "limit") {
                limit = qBound(1, value.toInt(), 100);
            }
        }
        if (exe.isEmpty() || session.isEmpty() || !sessionTranscriptProvider_) {
            finish(socket, "400 Bad Request");
            return;
        }
        const QString chat =
            sessionTranscriptProvider_(exe, session, offset, limit);
        if (chat.isEmpty()) {
            finish(socket, "404 Not Found");
            return;
        }
        finish(socket, "200 OK", chat.toUtf8(), "application/json");
        return;
    }
    if (path == "/m/transcript" && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        // 聊天页分页：id=待办 id，offset=从最新往旧跳过条数，limit=页大小。
        QString id;
        int offset = 0;
        int limit = 50;
        const QList<QByteArray> pairs = query.split('&');
        for (const QByteArray &pair : pairs) {
            const int eq = pair.indexOf('=');
            if (eq <= 0) {
                continue;
            }
            const QByteArray key = pair.left(eq);
            const QString value =
                QUrl::fromPercentEncoding(pair.mid(eq + 1));
            if (key == "id") {
                id = value;
            } else if (key == "offset") {
                offset = value.toInt();
            } else if (key == "limit") {
                limit = value.toInt();
            }
        }
        const QString transcript =
            transcriptProvider_ ? transcriptProvider_(id, offset, limit)
                                : QString();
        if (transcript.isEmpty()) {
            finish(socket, "404 Not Found");
            return;
        }
        finish(socket, "200 OK", transcript.toUtf8(), "application/json");
        return;
    }
    if (path == "/m/action" && method == "POST") {
        if (!hasCsrfHeader(headerLines)) {
            finish(socket, "403 Forbidden");
            return;
        }
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const QJsonObject obj = QJsonDocument::fromJson(body).object();
        const QString cmd = obj.value(QStringLiteral("cmd")).toString();
        if (!isAllowedAction(cmd)) {
            finish(socket, "403 Forbidden",
                   QByteArrayLiteral("{\"ok\":false,\"code\":403}"),
                   "application/json");
            return;
        }
        const QJsonObject result =
            actionHandler_
                ? actionHandler_(obj)
                : QJsonObject{{QStringLiteral("ok"), false},
                              {QStringLiteral("code"), 400}};
        const int code = result.value(QStringLiteral("code")).toInt(400);
        const char *status = code == 200   ? "200 OK"
                             : code == 403 ? "403 Forbidden"
                             : code == 409 ? "409 Conflict"
                                           : "400 Bad Request";
        finish(socket, status,
               QJsonDocument(result).toJson(QJsonDocument::Compact),
               "application/json");
        return;
    }
    // ---- 分片上传（并发 + 续传）：init → N 次 chunk(PUT) → done ----
    if (path == "/m/upload/init" && method == "POST") {
        routeChunkInit(socket, headerLines, query, body);
        return;
    }
    if (path == "/m/upload/chunk" && method == "PUT") {
        routeChunkWrite(socket, headerLines, query, body);
        return;
    }
    if (path == "/m/upload/done" && method == "POST") {
        routeChunkFinish(socket, true, headerLines, query, body);
        return;
    }
    if (path == "/m/upload/abort" && method == "POST") {
        routeChunkFinish(socket, false, headerLines, query, body);
        return;
    }
    if (path == "/m/upload" && method == "POST") {
        if (!hasCsrfHeader(headerLines)) {
            finish(socket, "403 Forbidden");
            return;
        }
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        // 定位信息走 query：id=待办 id（可空）、session/project/exe 给「从派发页
        // 直接进会话」的那条路（没有待办 id，只认会话工作目录）。文件名走
        // X-AgentRMC-Filename 头（percent 编码，兼容中文）；body 是原始字节。
        // 落盘与路径解析在主窗 uploadHandler。
        QJsonObject meta = queryMeta(query);
        meta.insert(QStringLiteral("filename"),
                    QUrl::fromPercentEncoding(
                        headerValue(headerLines, "x-agentrmc-filename")));
        const QJsonObject result =
            uploadHandler_ ? uploadHandler_(meta, body)
                           : QJsonObject{{QStringLiteral("ok"), false},
                                         {QStringLiteral("code"), 400}};
        const int code = result.value(QStringLiteral("code")).toInt(400);
        const char *status = code == 200   ? "200 OK"
                             : code == 404 ? "404 Not Found"
                             : code == 413 ? "413 Payload Too Large"
                                           : "400 Bad Request";
        finish(socket, status,
               QJsonDocument(result).toJson(QJsonDocument::Compact),
               "application/json");
        return;
    }
    // 手机上翻「电脑文件」：列会话 inbox（GET /m/files）与下载（GET /m/file）。
    // 定位字段跟 /m/upload 同一套；下载只认 inbox 里的 basename，具体校验在
    // 主窗（canonical 前缀 + 40MB 上限）。
    if (path == "/m/files" && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const QString body =
            inboxListProvider_ ? inboxListProvider_(queryMeta(query)) : QString();
        if (body.isEmpty()) {
            finish(socket, "404 Not Found");
            return;
        }
        finish(socket, "200 OK", body.toUtf8(), "application/json");
        return;
    }
    // 下载失败的 404（/m/file 与 /m/file/resolve 共用）。JSON body 给 GET 的调用方；
    // 页面的 HEAD 探活拿不到 body，所以原因再放进 X-AgentRMC-Error 应答头。
    // 「文件不在」与「文件在但不许下」必须分得开——以前一律 file_missing，页面
    // 只能说「可能已移动或删除」（2026-12-12 用户实测：无后缀的图标包）。
    const auto noFile = [this, socket](const Download &file) {
        const QByteArray reason =
            file.error == QLatin1String("file_refused")
                ? QByteArrayLiteral("file_refused")
                : QByteArrayLiteral("file_missing");
        finish(socket, "404 Not Found",
               QByteArrayLiteral("{\"ok\":false,\"error\":\"") + reason + "\"}",
               "application/json",
               QByteArrayLiteral("X-AgentRMC-Error: ") + reason + "\r\n");
    };
    if (path == "/m/file" && (method == "GET" || method == "HEAD")) {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const Download file =
            inboxFileProvider_ ? inboxFileProvider_(queryMeta(query)) : Download{};
        if (!file.ok || (file.data.isEmpty() && file.filePath.isEmpty())) {
            // 失败也要回一份**明确不是文件**的响应：以前 404 是空 body、无
            // Content-Type，Chrome 对 <a download> 会把它当空文件存成
            // file.txt（用户 2026-11-20 第三次报同一个症状）。现在页面先
            // HEAD 探活，看到这份 JSON 就在页面上报「文件不在了」。
            noFile(file);
            return;
        }
        serveDownload(socket, file, method == "HEAD",
                      headerValue(headerLines, "range"));
        return;
    }
    // /m/file/resolve：链接失效（文件被改名/移动）时的兜底。meta 与 /m/file 同
    // 一套，服务端负责在同目录里找真实文件；找不到同样回 JSON 404，不假装下成。
    if (path == "/m/file/resolve" && (method == "GET" || method == "HEAD")) {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const Download file =
            inboxFileResolveProvider_
                ? inboxFileResolveProvider_(queryMeta(query))
                : Download{};
        if (!file.ok || (file.data.isEmpty() && file.filePath.isEmpty())) {
            noFile(file);
            return;
        }
        serveDownload(socket, file, method == "HEAD",
                      headerValue(headerLines, "range"));
        return;
    }
    // 手机应用页图标：轮询 state 里只带 URL，图片本体走这里（浏览器按 URL 缓存，
    // 不再每 2.5s 重传一份 base64；128px 源图在所有手机 DPR 下都清晰）。
    if (path == "/m/appicon" && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const QString id = queryValue(query, "id");
        const QByteArray png =
            (!id.isEmpty() && appIconProvider_) ? appIconProvider_(id) : QByteArray();
        if (png.isEmpty()) {
            finish(socket, "404 Not Found");
            return;
        }
        finish(socket, "200 OK", png, "image/png",
               "X-Content-Type-Options: nosniff\r\n", "private, max-age=86400");
        return;
    }
    // 待办页头像图标：宿主的程序真实图标（前端圆形裁剪），同样带鉴权与私有缓存。
    if (path == "/m/agenticon" && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        const QString agent = queryValue(query, "agent");
        const QByteArray png =
            (!agent.isEmpty() && agentIconProvider_)
                ? agentIconProvider_(agent)
                : QByteArray();
        if (png.isEmpty()) {
            finish(socket, "404 Not Found");
            return;
        }
        finish(socket, "200 OK", png, "image/png",
               "X-Content-Type-Options: nosniff\r\n", "private, max-age=86400");
        return;
    }
    if (path.startsWith("/m/theme/") && method == "GET") {
        if (authDevice(headerLines) < 0) {
            finish(socket, "401 Unauthorized");
            return;
        }
        routeTheme(socket, path);
        return;
    }
    // 桥的 agent 侧路由（/notify /command /dispatch/* …）永不出现在这个口上。
    finish(socket, "404 Not Found");
}

void LanWebServer::routePair(QTcpSocket *socket,
                             const QList<QByteArray> &headerLines,
                             const QByteArray &body) {
    if (!hasCsrfHeader(headerLines)) {
        finish(socket, "403 Forbidden");
        return;
    }
    const QString ip = normalizedIp(socket->peerAddress().toString());
    const QDateTime now = QDateTime::currentDateTimeUtc();
    PairFail &fail = pairFails_[ip];
    if (fail.lockedUntil.isValid() && now < fail.lockedUntil) {
        finish(socket, "429 Too Many Requests");
        return;
    }
    const QJsonObject obj = QJsonDocument::fromJson(body).object();
    const QString code =
        normalizePairCode(obj.value(QStringLiteral("code")).toString());
    const bool ok = !pairingCode_.isEmpty() && now < pairingExpires_ &&
                    constantTimeEqual(code.toUtf8(),
                                      normalizePairCode(pairingCode_).toUtf8());
    if (!ok) {
        ++fail.count;
        if (fail.count >= kPairFailLimit) {
            fail.lockedUntil = now.addMSecs(kPairLockMs);
            fail.count = 0;
        }
        finish(socket, "401 Unauthorized",
               QByteArrayLiteral("{\"ok\":false}"), "application/json");
        return;
    }
    fail = PairFail{};
    const QString providedName =
        obj.value(QStringLiteral("name")).toString().simplified().left(40);
    const QString name =
        providedName.isEmpty() ? QString::fromUtf8("手机") : providedName;
    // 同一台手机再来配对：复用原设备记录，只换新令牌，不再 append 一条新的。
    // 身份只看两样：① 有效设备令牌（Cookie / X-AgentRMC-Token，最准）；
    // ② 手机浏览器自行持久化的稳定 deviceId（请求体 deviceId，或兜底 cookie
    // armc_did），服务端只存它的 SHA-256。IP 只记下来展示/排查，绝不作为身份
    // ——多台手机可能共用同一个出口 IP；没有 deviceId 就按新设备新增。
    QString rawDeviceId =
        obj.value(QStringLiteral("deviceId")).toString().trimmed();
    if (rawDeviceId.isEmpty()) {
        rawDeviceId = QUrl::fromPercentEncoding(
                          cookieValue(headerLines, "armc_did"))
                          .trimmed();
    }
    const QString deviceIdHash = deviceIdentityHash(rawDeviceId);
    QByteArray existingToken = headerValue(headerLines, "x-agentrmc-token");
    if (existingToken.isEmpty()) {
        existingToken = cookieToken(headerLines);
    }
    int existingIndex = -1;
    if (!existingToken.isEmpty()) {
        const QByteArray existingHash =
            QCryptographicHash::hash(existingToken, QCryptographicHash::Sha256)
                .toHex();
        for (int i = 0; i < devices_.size(); ++i) {
            if (constantTimeEqual(
                    existingHash,
                    devices_.at(i)
                        .toObject()
                        .value(QStringLiteral("tokenHash"))
                        .toString()
                        .toUtf8())) {
                existingIndex = i;
                break;
            }
        }
    }
    if (existingIndex < 0 && !deviceIdHash.isEmpty()) {
        // 同一 deviceId 若已有多条（并发配对/老数据残留），挑最近访问的一条，
        // 其余同 deviceId 的重复记录一起收拢。
        for (int i = 0; i < devices_.size(); ++i) {
            const QJsonObject device = devices_.at(i).toObject();
            if (device.value(QStringLiteral("deviceIdHash")).toString() !=
                deviceIdHash) {
                continue;
            }
            if (existingIndex < 0 ||
                deviceTime(device) >
                    deviceTime(devices_.at(existingIndex).toObject())) {
                existingIndex = i;
            }
        }
    }
    const QByteArray token = randomBytes(16).toHex();
    const QString tokenHash = QString::fromLatin1(
        QCryptographicHash::hash(token, QCryptographicHash::Sha256).toHex());
    if (existingIndex >= 0) {
        QJsonObject updated = devices_.at(existingIndex).toObject();
        if (!providedName.isEmpty()) {
            updated.insert(QStringLiteral("name"), providedName);
        }
        updated.insert(QStringLiteral("tokenHash"), tokenHash);
        if (!deviceIdHash.isEmpty()) {
            updated.insert(QStringLiteral("deviceIdHash"), deviceIdHash);
        }
        if (!ip.isEmpty()) {
            updated.insert(QStringLiteral("ip"), ip);
        }
        if (!updated.contains(QStringLiteral("pairedAt"))) {
            updated.insert(QStringLiteral("pairedAt"), isoNow());
        }
        updated.insert(QStringLiteral("lastSeen"), isoNow());
        if (!deviceIdHash.isEmpty()) {
            QJsonArray kept;
            for (int i = 0; i < devices_.size(); ++i) {
                if (i == existingIndex) {
                    kept.append(updated);
                    continue;
                }
                if (devices_.at(i)
                        .toObject()
                        .value(QStringLiteral("deviceIdHash"))
                        .toString() == deviceIdHash) {
                    continue;  // 同一 deviceId 的其余重复记录
                }
                kept.append(devices_.at(i));
            }
            devices_ = kept;
        } else {
            devices_.replace(existingIndex, updated);
        }
    } else {
        QJsonObject device{
            {QStringLiteral("id"),
             QString::fromLatin1(randomBytes(4).toHex())},
            {QStringLiteral("name"), name},
            {QStringLiteral("tokenHash"), tokenHash},
            {QStringLiteral("ip"), ip},
            {QStringLiteral("pairedAt"), isoNow()},
            {QStringLiteral("lastSeen"), isoNow()},
        };
        if (!deviceIdHash.isEmpty()) {
            device.insert(QStringLiteral("deviceIdHash"), deviceIdHash);
        }
        devices_.append(device);
    }
    lastPersist_ = now;
    emit devicesChanged(devices_);
    // 配对码/令牌不落日志。cookie 限 /m 路径，HttpOnly 防脚本偷，Strict 防跨站带。
    // Max-Age 必须带：不带是会话级 Cookie，手机浏览器一关就丢，每次重启宿主
    // 都要重新扫码（用户 2026-11-16）。设备随时可在系统页吊销，长 Cookie 无妨。
    const QByteArray cookie = "Set-Cookie: armc_dev=" + token +
                              "; Path=/m; HttpOnly; SameSite=Strict; " +
                              "Max-Age=31536000\r\n";
    finish(socket, "200 OK", QByteArrayLiteral("{\"ok\":true}"),
           "application/json", cookie);
}

void LanWebServer::routeTheme(QTcpSocket *socket, const QByteArray &path) {
    if (themeRoot_.isEmpty()) {
        finish(socket, "404 Not Found");
        return;
    }
    const QString rel = QUrl::fromPercentEncoding(
        path.mid(QByteArrayLiteral("/m/theme/").size()));
    if (rel.isEmpty() || rel.contains(QLatin1Char('\\')) ||
        QDir::isAbsolutePath(rel)) {
        finish(socket, "404 Not Found");
        return;
    }
    const QStringList segments = rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &segment : segments) {
        if (segment == QStringLiteral("..") || segment == QStringLiteral(".")) {
            finish(socket, "404 Not Found");
            return;
        }
    }
    // canonical 解析后必须仍在主题根内：软链指出去也不行。
    const QString rootCanon = QDir(themeRoot_).canonicalPath();
    const QFileInfo info(QDir(themeRoot_).absoluteFilePath(rel));
    const QString canon = info.canonicalFilePath();
    if (rootCanon.isEmpty() || canon.isEmpty() ||
        !canon.startsWith(rootCanon + QLatin1Char('/'))) {
        finish(socket, "404 Not Found");
        return;
    }
    const QString suffix = info.suffix().toLower();
    const char *type = suffix == QStringLiteral("png")    ? "image/png"
                       : suffix == QStringLiteral("jpg")  ? "image/jpeg"
                       : suffix == QStringLiteral("jpeg") ? "image/jpeg"
                       : suffix == QStringLiteral("webp") ? "image/webp"
                       : suffix == QStringLiteral("gif")  ? "image/gif"
                                                          : nullptr;
    if (type == nullptr) {
        finish(socket, "404 Not Found");
        return;
    }
    QFile file(canon);
    if (!file.open(QIODevice::ReadOnly) || file.size() > kMaxThemeBytes) {
        finish(socket, "404 Not Found");
        return;
    }
    finish(socket, "200 OK", file.readAll(), type, QByteArray(),
           "private, max-age=600");
}

int LanWebServer::authDevice(const QList<QByteArray> &headerLines) {
    QByteArray token = headerValue(headerLines, "x-agentrmc-token");
    if (token.isEmpty()) {
        token = cookieToken(headerLines);
    }
    if (token.isEmpty()) {
        return -1;
    }
    const QByteArray hash =
        QCryptographicHash::hash(token, QCryptographicHash::Sha256).toHex();
    for (int i = 0; i < devices_.size(); ++i) {
        const QJsonObject device = devices_.at(i).toObject();
        if (!constantTimeEqual(
                hash,
                device.value(QStringLiteral("tokenHash")).toString().toUtf8())) {
            continue;
        }
        const QDateTime now = QDateTime::currentDateTimeUtc();
        QJsonObject updated = device;
        updated.insert(QStringLiteral("lastSeen"), isoNow());
        devices_.replace(i, updated);
        // 手机 2.5s 一轮询：lastSeen 落盘节流 30s，别每轮写一次配置。
        if (!lastPersist_.isValid() ||
            lastPersist_.msecsTo(now) > kPersistThrottleMs) {
            lastPersist_ = now;
            emit devicesChanged(devices_);
        }
        return i;
    }
    return -1;
}

void LanWebServer::finish(QTcpSocket *socket, const char *status,
                          const QByteArray &body, const char *contentType,
                          const QByteArray &extraHeaders,
                          const char *cacheControl) {
    // 走到这里时 socket 可能已经不在了：调用链上的 provider（主窗派发、
    // 上传收尾）会跑嵌套事件循环，客户端在那期间断开就会被回收。
    if (!live_.contains(socket)) {
        return;
    }
    QByteArray response =
        QByteArray("HTTP/1.1 ") + status + "\r\nConnection: close\r\n";
    if (contentType != nullptr) {
        response += QByteArray("Content-Type: ") + contentType + "\r\n";
    }
    if (cacheControl != nullptr) {
        response += QByteArray("Cache-Control: ") + cacheControl + "\r\n";
    }
    response += extraHeaders;
    response += "Content-Length: " + QByteArray::number(body.size()) +
                "\r\n\r\n";
    response += body;
    socket->write(response);
    if (!lanTracePath().isEmpty()) {
        const QByteArray label = traceReq_.take(socket);
        lanTrace("RES " + QByteArray(status) + " len=" +
                 QByteArray::number(body.size()) + " " + label);
    }
    buffers_.remove(socket);
    socket->disconnectFromHost();
}

void LanWebServer::serveDownload(QTcpSocket *socket, const Download &file,
                                 bool headOnly, const QByteArray &rangeHeader) {
    if (!live_.contains(socket)) {
        return;
    }
    // Content-Disposition 双写：filename* 用 RFC 5987 带中文，filename 给老
    // 客户端一个纯 ASCII 兜底（非 ASCII 一律换下划线）。文件名只来自**解析后的
    // 真实文件**，不信页面传来的 rel/name——否则斜杠、空名都会被浏览器当成
    // 「没有文件名」，最后又存成 file.txt。
    QByteArray ascii;
    for (const QChar c : file.name) {
        ascii += (c.unicode() < 128 && c != QLatin1Char('"') &&
                  c != QLatin1Char('\\'))
                     ? QByteArray(1, static_cast<char>(c.unicode()))
                     : QByteArray("_");
    }
    const QByteArray headers =
        QByteArray("Content-Disposition: attachment; filename=\"") + ascii +
        "\"; filename*=UTF-8''" + QUrl::toPercentEncoding(file.name) + "\r\n" +
        "X-Content-Type-Options: nosniff\r\n";
    const QByteArray type = file.contentType.isEmpty()
                                ? QByteArray("application/octet-stream")
                                : file.contentType;

    // ---- 内存体（主题素材 / 小文件 / 已包好的 zip）：一次写完 ----
    if (file.filePath.isEmpty()) {
        if (!headOnly) {
            finish(socket, "200 OK", file.data, type.constData(), headers,
                   "no-store");
            return;
        }
        QByteArray response =
            QByteArray("HTTP/1.1 200 OK\r\nConnection: close\r\n") +
            "Content-Type: " + type + "\r\n" +
            "Cache-Control: no-store\r\n" + headers + "Content-Length: " +
            QByteArray::number(file.data.size()) + "\r\n\r\n";
        socket->write(response);
        buffers_.remove(socket);
        socket->disconnectFromHost();
        return;
    }

    // ---- 磁盘文件：流式发送 ----
    auto *f = new QFile(file.filePath);
    if (!f->open(QIODevice::ReadOnly)) {
        delete f;
        finish(socket, "404 Not Found",
               QByteArray("{\"ok\":false,\"error\":\"file_missing\"}"),
               "application/json");
        return;
    }
    const qint64 fileSize = f->size();

    // Range：只支持单段 `bytes=a-b` / `bytes=a-` / `bytes=-n`。手机端靠它多连接
    // 并行下同一个文件（下载提速的主要来源）；多段 Range 回 200 整包，不假装支持。
    qint64 start = 0;
    qint64 end = fileSize - 1;
    bool partial = false;
    bool unsatisfiable = false;
    const QByteArray range = rangeHeader.trimmed();
    if (!headOnly && range.startsWith("bytes=") && !range.contains(',')) {
        const QByteArray spec = range.mid(6).trimmed();
        const int dash = spec.indexOf('-');
        if (dash >= 0) {
            const QByteArray a = spec.left(dash).trimmed();
            const QByteArray b = spec.mid(dash + 1).trimmed();
            if (a.isEmpty()) {
                // bytes=-N：最后 N 字节
                const qint64 n = b.toLongLong();
                if (n > 0) {
                    start = qMax<qint64>(0, fileSize - n);
                    end = fileSize - 1;
                    partial = true;
                }
            } else {
                start = a.toLongLong();
                end = b.isEmpty() ? fileSize - 1
                                  : qMin(b.toLongLong(), fileSize - 1);
                partial = true;
                // 起点越过文件末尾（或倒挂）：RFC 7233 要求回 416，不能悄悄
                // 退化成 200 整包——那样并行下载会拿到错位的段。
                if (start >= fileSize || end < start) {
                    unsatisfiable = true;
                }
            }
        }
    }
    if (unsatisfiable) {
        // 416 并告诉客户端真实长度，它才知道该怎么重切。
        QByteArray response =
            QByteArray("HTTP/1.1 416 Range Not Satisfiable\r\n"
                       "Connection: close\r\nContent-Range: bytes */") +
            QByteArray::number(fileSize) + "\r\nContent-Length: 0\r\n\r\n";
        socket->write(response);
        delete f;
        buffers_.remove(socket);
        socket->disconnectFromHost();
        return;
    }
    if (!partial) {
        start = 0;
        end = fileSize - 1;
    }
    const qint64 entitySize = fileSize <= 0 ? 0 : (end - start + 1);

    // zip 包壳：只包整文件（Range + zip 一起用没有意义，浏览器也不会这么问）。
    const bool wrap = file.zipWrap && !partial;
    SendState st;
    st.file = f;
    st.offset = start;
    st.remaining = entitySize;
    st.zipWrap = wrap;
    st.tailSent = !wrap;
    // Range 起点：文件句柄必须挪到 start，否则发出去的是文件开头那一段
    // （2026-11-29 实测：并行下载拼出来整段错位，就是漏了这一步）。
    if (start > 0 && !f->seek(start)) {
        delete f;
        finish(socket, "500 Internal Server Error");
        return;
    }
    if (wrap) {
        // [local header][文件字节][central dir][EOCD]。文件名 UTF-8、store 不压缩。
        const QByteArray fn = (file.zipInnerName.isEmpty() ? file.name
                                                           : file.zipInnerName)
                                  .toUtf8();
        const quint32 crc = file.zipCrc;
        const quint32 size = static_cast<quint32>(qMax<qint64>(0, entitySize));
        QByteArray head;
        auto put16 = [&head](quint16 v) {
            head.append(static_cast<char>(v & 0xFF));
            head.append(static_cast<char>((v >> 8) & 0xFF));
        };
        auto put32 = [&head](quint32 v) {
            head.append(static_cast<char>(v & 0xFF));
            head.append(static_cast<char>((v >> 8) & 0xFF));
            head.append(static_cast<char>((v >> 16) & 0xFF));
            head.append(static_cast<char>((v >> 24) & 0xFF));
        };
        put32(0x04034b50);
        put16(20);
        put16(0x0800);
        put16(0);
        put16(0);
        put16(0x21);
        put32(crc);
        put32(size);
        put32(size);
        put16(static_cast<quint16>(fn.size()));
        put16(0);
        head.append(fn);
        st.zipHead = head;
        QByteArray tail;
        auto t16 = [&tail](quint16 v) {
            tail.append(static_cast<char>(v & 0xFF));
            tail.append(static_cast<char>((v >> 8) & 0xFF));
        };
        auto t32 = [&tail](quint32 v) {
            tail.append(static_cast<char>(v & 0xFF));
            tail.append(static_cast<char>((v >> 8) & 0xFF));
            tail.append(static_cast<char>((v >> 16) & 0xFF));
            tail.append(static_cast<char>((v >> 24) & 0xFF));
        };
        const quint32 cdOffset = static_cast<quint32>(head.size()) + size;
        t32(0x02014b50);
        t16(20);
        t16(20);
        t16(0x0800);
        t16(0);
        t16(0);
        t16(0x21);
        t32(crc);
        t32(size);
        t32(size);
        t16(static_cast<quint16>(fn.size()));
        t16(0);
        t16(0);
        t16(0);
        t16(0);
        t32(0);
        t32(0);
        tail.append(fn);
        const quint32 cdSize = static_cast<quint32>(tail.size());
        t32(0x06054b50);
        t16(0);
        t16(0);
        t16(1);
        t16(1);
        t32(cdSize);
        t32(cdOffset);
        t16(0);
        st.zipTail = tail;
    }

    const qint64 contentLength =
        entitySize + (wrap ? st.zipHead.size() + st.zipTail.size() : 0);
    QByteArray response =
        QByteArray(partial ? "HTTP/1.1 206 Partial Content\r\n"
                           : "HTTP/1.1 200 OK\r\n");
    response += "Connection: close\r\n";
    response += "Content-Type: " + type + "\r\n";
    response += "Cache-Control: no-store\r\n";
    // zip 包壳的实体 Range 不了：带 Range 进来时 wrap 不生效（见上），发出去的是
    // **原始文件**的那一段，长度与这里声明的包壳长度对不上。页面照着这个头去
    // 4 路并行，拼出来就短一截，只能整个退回浏览器从头再下一遍——进度先冲到
    // 75% 再归零（2026-12-13）。所以包壳时不宣传 Range，页面走单连接。
    if (!wrap) {
        response += "Accept-Ranges: bytes\r\n";
    }
    response += headers;
    if (partial) {
        response += "Content-Range: bytes " + QByteArray::number(start) + "-" +
                    QByteArray::number(end) + "/" +
                    QByteArray::number(fileSize) + "\r\n";
    }
    response += "Content-Length: " + QByteArray::number(contentLength) +
                "\r\n\r\n";
    socket->write(response);
    buffers_.remove(socket);
    if (headOnly) {
        delete f;
        socket->disconnectFromHost();
        return;
    }
    sends_.insert(socket, st);
    pumpDownload(socket);
}

// 边读边发：一次最多一块 256KB，发到 Qt 写缓冲高水位就停下，等 bytesWritten
// 把水位降下去再续。内存恒定，界面线程不会被一次几 GB 的 write 堵住。
void LanWebServer::pumpDownload(QTcpSocket *socket) {
    if (!live_.contains(socket)) {
        forgetSocket(socket);  // 幂等：把残留的 SendState/QFile 收掉
        return;
    }
    auto it = sends_.find(socket);
    if (it == sends_.end()) {
        return;
    }
    SendState &st = *it;
    // 块大小与水位是量出来的（回环 256MB，同一台机器）：
    //   256KB 块 + 4MB 水位  → 336 MB/s（比改前慢 25%，循环与唤醒开销吃掉优势）
    //   1MB 块 + 16MB 水位   → 345 MB/s（仍慢）
    //   4MB 块 + 32MB 水位   → 见下方注释，与「一次 write 整包」持平
    // 结论：块要够大，让内核一次多拷一点；水位要够深，别让发送节奏变成
    // 「发一块、等一次唤醒」。内存上限恒定 32MB，与文件大小无关。
    constexpr qint64 kChunk = 4 * 1024 * 1024;
    constexpr qint64 kHighWater = 32 * 1024 * 1024;
    while (st.file != nullptr && socket->bytesToWrite() < kHighWater) {
        if (st.remaining <= 0) {
            if (!st.tailSent) {
                socket->write(st.zipTail);
                st.tailSent = true;
                continue;
            }
            st.file->close();
            delete st.file;
            st.file = nullptr;
            sends_.remove(socket);
            socket->disconnectFromHost();
            return;
        }
        const qint64 want = qMin(kChunk, st.remaining);
        const QByteArray block = st.file->read(want);
        if (block.isEmpty()) {
            // 文件被截短（agent 边写边下）：按已经声明的长度收尾，客户端会报
            // 「传输不完整」——这比静默成功好，页面至少知道没下全。
            st.file->close();
            delete st.file;
            st.file = nullptr;
            sends_.remove(socket);
            socket->abort();
            return;
        }
        if (st.zipHead.size() > 0) {
            socket->write(st.zipHead);
            st.zipHead.clear();
        }
        socket->write(block);
        st.offset += block.size();
        st.remaining -= block.size();
    }
}

void LanWebServer::dropSocket(QTcpSocket *socket) {
    if (!live_.contains(socket)) {
        forgetSocket(socket);
        return;
    }
    buffers_.remove(socket);
    drain_.remove(socket);
    streamAbort(socket);
    traceReq_.remove(socket);
    auto it = sends_.find(socket);
    if (it != sends_.end()) {
        if (it->file != nullptr) {
            it->file->close();
            delete it->file;
        }
        sends_.remove(socket);
    }
    socket->abort();
}

// 连接被回收时的唯一清理点（disconnected 和 destroyed 都会走到，必须幂等）。
// 注意：socket 此刻可能已经析构，只拿它的指针值当 key，绝不调用它的成员。
void LanWebServer::forgetSocket(QTcpSocket *socket) {
    live_.remove(socket);
    buffers_.remove(socket);
    drain_.remove(socket);
    traceReq_.remove(socket);
    auto send = sends_.find(socket);
    if (send != sends_.end()) {
        if (send->file != nullptr) {
            send->file->close();
            delete send->file;
        }
        sends_.remove(socket);
    }
    auto stream = streams_.find(socket);
    if (stream != streams_.end()) {
        if (stream->file != nullptr) {
            stream->file->close();
            delete stream->file;
        }
        QFile::remove(stream->tmpPath);
        streams_.remove(socket);
    }
    // 还排在延后回收名单里就被别的路径析构了（目前只有 stop 连带删子对象）：
    // 摘掉，别让 flushRetired 对野指针再发一次 deleteLater。
    retired_.remove(socket);
}

// 断开的连接什么时候回收。以前 disconnected 直接 deleteLater——嵌套事件循环
// 会把它就地执行掉，而 Qt 的 socket 读路径还在栈上（见 handling_）。处理链
// 在途时只登记，归零后由 flushRetired 统一回收；平时（没有 provider 在跑）
// 照旧立刻 deleteLater，不留已断开的连接占着。
void LanWebServer::retireSocket(QTcpSocket *socket) {
    if (handling_ == 0) {
        socket->deleteLater();
        return;
    }
    retired_.insert(socket);
}

// 最外层处理链退完（handling_ 归零）时调用。这里的 deleteLater 发生在
// onReadable 自己的栈帧里：要等 onReadable 返回、Qt 的 readyRead 发射整条
// 退回事件循环之后才会真的析构，那时谁都没有这条连接的指针了。
void LanWebServer::flushRetired() {
    const QList<QTcpSocket *> sockets = retired_.values();
    retired_.clear();
    for (QTcpSocket *socket : sockets) {
        socket->deleteLater();
    }
}

// 手机页：与桌面外壳同一份数据契约（/m/state = lanShellState 裁剪版），
// 动作走 /m/action 白名单 → 主窗 handleWebAction，页面里不另存状态机。
// 排版竖屏单列、底部页签（拇指区）、触控目标 ≥44px、滚动条隐藏。
// http:// 不是安全上下文：没有后台推送/麦克风，实时性靠页面可见时 2.5s 轮询。
QString LanWebServer::mobileHtml() const {
    return QString::fromUtf8(R"HTML(<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>AgentRMC</title>
<style>
 :root{
  color-scheme:light;
  /* classic 浅色两停同色（平涂）；美术主题由 state.theme 覆写为各自的 card.bg/card.bg2。 */
  --bg:#f3f5f8;--surface:#ffffff;--surface2:#ffffff;
  --text:#171e2a;--text-soft:#1c2331;--text-dim:#2a323f;--muted:#48525f;--muted2:#5a6472;
  --ghost:#4a5361;--faint:#8f98a3;--line:#c9d0d9;--accent:#4f8cff;
  --accent-hover:#6299ff;--on-accent:#ffffff;--danger:#e5484d;--warn:#d29922;
  --ok:#3fb950;--pending:#f0883e;--info:#58a6ff;
  --w6:rgba(15,23,42,.047);--w8:rgba(15,23,42,.063);--w10:rgba(15,23,42,.078);
  --w14:rgba(15,23,42,.110);--w18:rgba(15,23,42,.141);--w30:rgba(15,23,42,.235);
  --a26:rgba(79,140,255,.102);--a36:rgba(79,140,255,.141);--a64:rgba(79,140,255,.251)}
 /* 手机页若有原生 select（以及未来新增）：展开层同样跟主题实色面板+主题字色，
    配合 applyTheme 设置的 color-scheme，深色主题下不会白底浅字。 */
 select{font-size:13px;color:var(--text);background:var(--w8);
   border:1px solid var(--w14);border-radius:10px;padding:0 10px;
   min-height:44px;box-sizing:border-box;outline:none}
 select:focus{outline:none;border-color:var(--a64);background:var(--w10)}
 select option, select optgroup{background-color:var(--panel,var(--surface));
   color:var(--text)}
 select option:checked, select option:hover{
   background-color:var(--option-hi,var(--a36,var(--a26)));color:var(--text)}
 select option:disabled{color:var(--faint)}
 *{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
 html,body{margin:0;height:100%;color:var(--text);
   font-family:"Microsoft YaHei UI","Segoe UI",system-ui,sans-serif}
 body{display:flex;flex-direction:column;height:100dvh;overflow:hidden;
   background:var(--bg)}
 [hidden]{display:none !important}
 button{font-family:inherit;touch-action:manipulation}
 /* 配对屏 */
 #pair{flex:1;display:flex;align-items:center;justify-content:center;padding:24px}
 .pbox{width:100%;max-width:360px;display:flex;flex-direction:column;gap:12px;
   padding:28px 22px;border-radius:18px;border:1px solid var(--w18);
   background:linear-gradient(180deg,var(--surface),var(--surface2))}
 .plogo{width:44px;height:44px;border-radius:12px;background:var(--accent);
   color:var(--on-accent);font-weight:700;font-size:22px;display:flex;
   align-items:center;justify-content:center}
 .pbox h2{margin:0;font-size:18px}
 .pbox p{margin:0;font-size:13px;color:var(--muted);line-height:1.6}
 .pbox input{font-size:16px;color:var(--text);background:var(--w6);
   border:1px solid var(--w14);border-radius:10px;padding:12px;font-family:inherit}
 .pbox input:focus{outline:none;border-color:var(--accent);background:var(--w8)}
 #pairErr{font-size:13px;color:var(--danger);min-height:18px;line-height:1.5}
 #pairTech{font-size:11px;color:var(--muted2);word-break:break-all;line-height:1.45}
 /* 应用骨架 */
 #app{flex:1;display:flex;flex-direction:column;min-height:0}
 .dot{width:8px;height:8px;border-radius:4px;background:var(--faint);flex:0 0 8px}
 .dot.on{background:var(--ok)}
 .dot.bad{background:var(--danger)}
 .spacer{margin-left:auto}
 .tsw{flex:0 0 auto;width:32px;height:32px;margin:0 -4px 0 0;display:flex;
   align-items:center;justify-content:center;border:0;border-radius:50%;
   background:transparent;color:var(--muted);padding:0}
 .tsw:active{background:var(--w10)}
 .tsw svg{width:20px;height:20px;display:block}
 #offline{flex:0 0 auto;margin:0 14px 6px;padding:8px 12px;border-radius:10px;
   font-size:13px;color:var(--pending);background:var(--w6);border:1px solid var(--w14)}
 /* 手机页去掉 AgentRMC 品牌行后：原来挂在 #top 上的安全区上边距接到内容区。 */
 #pages{flex:1 1 auto;min-height:0;display:flex;flex-direction:column;
   padding-top:calc(12px + env(safe-area-inset-top))}
 .page{flex:1;min-height:0;display:flex;flex-direction:column}
 .scroll{flex:1;min-height:0;overflow-y:auto;scrollbar-width:none;
   padding:6px 14px 18px;-webkit-overflow-scrolling:touch}
 .scroll::-webkit-scrollbar{width:0;height:0}
/* 待办列表参考 QQ 消息列表：纯白/实色底 + 左侧圆形程序图标头像 + 右侧两行文字，
   不做边框卡片盒；行间只靠留白分隔，按压/选中才浮出圆角底色。
   分两层：.hint 是手势底下露出来的动作提示，.face 是行面。 */
 /* 手机随行的原生顶栏取页面顶部颜色（取样点在 y≈10px）：这段留白必须让
    elementFromPoint 命中不透明底色，别落到下面的半透明筛选条上——它的
    rgba(255,255,255,.075) 会被取色脚本忽略 alpha 当白色 → 原生顶栏变白。 */
 body.worktab #pages,body.worktab #pwork,body.worktab #tabbar{background:var(--surface)}
/* 美术主题 card.bg 是半透明：行面自身留半透明质感，页头/列表区不再叠一层，避免插画被压黑或出现条纹。 */
 body.art.worktab #pages,body.art.worktab #pwork,body.art.worktab #tabbar{background:transparent}
#pwork #list.scroll{padding:4px 6px 14px}
.card{position:relative;margin-bottom:2px;border-radius:13px;overflow:hidden;
  background:transparent;touch-action:pan-y;-webkit-user-select:none;user-select:none;
  -webkit-touch-callout:none;isolation:isolate}
.face{position:relative;display:flex;align-items:flex-start;gap:12px;
  padding:10px;border-radius:13px;border:0;
  background:var(--surface);box-shadow:none;
  transition:transform .24s cubic-bezier(.2,.8,.2,1),opacity .18s ease,
    background .14s ease,padding-left .2s ease;
  will-change:transform}
.face:active{background:var(--w8)}
.ava{position:relative;flex:0 0 50px;width:50px;height:50px;border-radius:50%;
  display:flex;align-items:center;justify-content:center;color:#fff;
  font-weight:700;line-height:1;letter-spacing:.2px;flex-shrink:0}
.ava-ic{position:absolute;inset:0;width:100%;height:100%;border-radius:50%;
  object-fit:cover;display:block;background:var(--surface)}
.cbody{flex:1 1 auto;min-width:0;padding-top:2px}
/* 滑动提示：右滑露左边「启动 Agent」，左滑露右边「标为已处理」。
   底色用 ::before 上色再压不透明度，换主题不用改这里。 */
.hint{position:absolute;inset:0;display:flex;align-items:center;gap:5px;
  font-size:12px;font-weight:600;opacity:0;pointer-events:none;
  transition:opacity .14s linear}
.hint::before{content:'';position:absolute;inset:0}
.hint>*{position:relative}
.hint .ic{width:24px;height:24px;border-radius:50%;display:flex;
  align-items:center;justify-content:center;font-size:11px;flex:0 0 24px;
  box-shadow:0 2px 8px var(--w14);transition:transform .16s ease}
.hint .label{white-space:nowrap}
.hint.l{justify-content:flex-start;padding-left:10px;color:var(--accent)}
.hint.l::before{background:var(--accent);opacity:.14}
.hint.l .ic{background:var(--accent);color:var(--on-accent)}
.hint.r{justify-content:flex-end;padding-right:10px;color:var(--danger)}
.hint.r::before{background:var(--danger);opacity:.14}
.hint.r .ic{background:var(--danger);color:#fff}
.hint.armed{font-weight:700}
.hint.armed .ic{transform:scale(1.12)}
 .l1{display:flex;align-items:center;gap:6px;min-width:0}
 .name{font-weight:600;font-size:16px;line-height:1.35;color:var(--text);
   overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap;flex:0 1 auto;min-width:0}
 .stage{font-size:10px;font-weight:600;flex:0 0 auto;line-height:1.4;padding:1px 6px;
   border-radius:5px;background:var(--w6);white-space:nowrap;
   background:color-mix(in srgb,currentColor 11%,transparent)}
 .time{margin-left:auto;font-size:12px;color:var(--faint);flex:0 0 auto;
   white-space:nowrap;font-variant-numeric:tabular-nums;padding-left:4px}
 /* 第二行像 QQ「来源：摘要…」单行收起：来源（项目）在前，消息纯文本摘要紧跟。 */
 .sub{display:flex;align-items:baseline;margin-top:6px;min-width:0;
   overflow:hidden;white-space:nowrap;font-size:13px;line-height:1.45}
 .where{font-size:13px;line-height:1.45;color:var(--muted2);flex:0 0 auto;max-width:46%;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .wsep{flex:0 0 auto;color:var(--faint);font-size:12px;padding:0 2px}
 .msg{font-size:13px;line-height:1.45;color:var(--muted);flex:1 1 0;min-width:0;display:block;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .notice{font-size:13px;color:var(--text-dim);margin-top:8px;padding:8px 10px;
   border-radius:8px;background:var(--w6);border:1px solid var(--w14);
   line-height:1.5;word-break:break-word}
 .acts{display:flex;gap:8px;margin-top:10px;flex-wrap:wrap}
 .acts.single{margin-top:8px;justify-content:flex-end}
 .acts .btn{flex:1 1 0;min-width:0}
 .icobtn{min-width:44px;height:40px;padding:0 12px;font-size:16px;
   border-radius:10px;border:1px solid var(--w18);background:var(--w6);
   color:var(--text-dim)}
 .icobtn:active{background:var(--w10)}
 .hbtn{min-height:38px;padding:6px 11px;font-size:13px;border-radius:10px;
   border:1px solid var(--w18);background:var(--w6);color:var(--text-dim)}
 .hbtn.on{background:var(--accent);border-color:var(--accent);color:var(--on-accent)}
 .hbtn:disabled{opacity:.45}
 /* 多选是低频操作：从顶栏移入手势提示行；负上下外边距让提示行视觉收紧，
    按钮本身仍保 44px 触控高度。 */
 #multiSw{flex:0 0 auto;min-height:44px;min-width:42px;margin:-7px 0;padding:0 8px;
   border:0;background:transparent;color:var(--accent);font-size:12px;
   font-weight:600;border-radius:8px}
 #multiSw.on{font-weight:700}
 #multiSw:active{background:var(--w6)}
 #multiSw:disabled{opacity:.4}
 #workHint{flex:0 0 auto;margin:0 10px 0 16px;font-size:11px;line-height:1.4;
   color:var(--muted2);display:flex;align-items:center;gap:4px;min-height:30px}
 #workHintText{flex:1 1 auto;min-width:0;display:block;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
/* 多选：行原位让出勾选圈，选中整行淡色高亮；不再整表重建。 */
.card.sel .face{background:var(--a26)}
.card.multi .face{padding-left:44px}
.card.multi .zrestart{display:none}
.chk{position:absolute;left:9px;top:23px;width:24px;height:24px;border-radius:50%;
  border:2px solid var(--w30);background:var(--surface);display:flex;align-items:center;
  justify-content:center;color:var(--on-accent);opacity:0;transform:scale(.55);
  transition:opacity .16s ease,transform .2s cubic-bezier(.2,.9,.3,1.25),
    background .14s,border-color .14s,box-shadow .14s}
.card.multi .chk{opacity:1;transform:scale(1)}
.chk.on{background:var(--accent);border-color:var(--accent);
  box-shadow:0 2px 7px var(--a36)}
.chk.on::before{content:'';width:8px;height:4px;border-left:2px solid currentColor;
  border-bottom:2px solid currentColor;transform:rotate(-45deg) translate(1px,-1px)}
.chk.pop{animation:chkpop .24s ease}
@keyframes chkpop{0%{transform:scale(1)}45%{transform:scale(1.18)}100%{transform:scale(1)}}
/* 销账动效：手势松手时从当前位置滑出；批量操作则先滑出再收高。 */
.card.gone{overflow:hidden;pointer-events:none;
  transition:max-height .22s ease .12s,margin-bottom .22s ease .12s}
/* 批量销账：原位轻移淡出，高度等字快看不见了再收，避免正文被横向切一块。 */
.card.gone:not(.swiped){transition:max-height .18s ease .18s,
  margin-bottom .18s ease .18s}
.card.gone:not(.swiped) .face{animation:ackOut .18s ease-in forwards}
.card.gone.swiped .face{animation:none}
@keyframes ackOut{55%{opacity:.5}to{transform:translateX(-16px) scale(.985);
  opacity:0}}
#batchBar{flex:0 0 auto;display:flex;gap:7px;align-items:center;
  padding:9px;margin:0 12px 9px;background:var(--surface);
  border:1px solid var(--w18);border-radius:15px;
  box-shadow:0 7px 22px var(--w14);animation:rise .22s cubic-bezier(.22,.61,.36,1)}
@keyframes rise{from{transform:translateY(12px);opacity:0}to{transform:none;opacity:1}}
#batchBar .btn{min-height:44px;padding:8px 11px}
#batchBar .btn.primary{flex:1 1 auto;min-width:0;white-space:nowrap}
#batchCount{flex:0 0 auto;font-size:12px;font-weight:700;color:var(--accent);
  background:var(--a26);border-radius:10px;padding:5px 8px;white-space:nowrap}
#batchAll{flex:0 0 auto;min-height:44px;padding:0 9px;font-size:13px}
#batchCancel{flex:0 0 auto;padding-left:10px;padding-right:10px}
/* 底部提示：颜色反转（浅色主题深底白字、深色主题浅底黑字），不用另配一套。
   z-index 要压过图片查看器（见 .imgview）：浮层里点「保存到手机」，文件已被
   删掉时那句话以前被黑底整个盖住，等于没报。 */
#toast{position:fixed;left:50%;bottom:calc(110px + env(safe-area-inset-bottom,0px));
  transform:translate(-50%,10px);opacity:0;pointer-events:none;
  z-index:2147483002;
  max-width:76vw;text-align:center;line-height:1.45;font-size:13px;font-weight:600;
  padding:9px 16px;border-radius:20px;background:var(--text);color:var(--bg);
  transition:opacity .18s ease,transform .18s ease,bottom .18s ease}
#toast.on{opacity:1;transform:translate(-50%,0)}
/* 下载进度浮层（用户 2026-12-13：优化局域网附件下载的进度显示）：贴在页签
   上方的一条，一行放完——文件名、百分比/速度/剩余时间、取消，下面一根细进度条。
   层级同样压过图片查看器：从浮层里保存时也看得见自己在下。 */
#dlHud{position:fixed;left:10px;right:10px;z-index:2147483001;
  bottom:calc(78px + env(safe-area-inset-bottom,0px));
  padding:7px 8px 9px 14px;border-radius:14px;
  border:1px solid var(--w14);background:var(--panel,var(--surface));
  box-shadow:0 7px 22px var(--w14);
  opacity:0;transform:translateY(10px);
)HTML") + QString::fromUtf8(R"HTML(  transition:opacity .18s ease,transform .18s ease}
#dlHud.on{opacity:1;transform:none}
)HTML") + QString::fromUtf8(R"HTML(#dlHud[hidden]{display:none !important}
/* 浮层亮着时提示往上让一位：浮层顶在底部按钮栏上方、高约 60px，原位会压到文件名。 */
body.dling #toast{bottom:calc(150px + env(safe-area-inset-bottom,0px))}
.dlrow{display:flex;align-items:center;gap:8px;min-width:0}
.dlname{flex:1 1 auto;min-width:0;display:flex;white-space:nowrap;
  font-size:13px;font-weight:600;color:var(--text)}
.dlname i{font-style:normal;min-width:0;overflow:hidden;text-overflow:ellipsis}
.dlstat{flex:0 0 auto;font-size:11.5px;color:var(--muted2);white-space:nowrap;
  font-variant-numeric:tabular-nums}
.dlx{flex:0 0 auto;min-height:32px;min-width:44px;padding:0 10px;
  border-radius:9px;border:1px solid var(--w18);background:transparent;
  color:var(--text-dim);font-family:inherit;font-size:12.5px}
.dlx:active{background:var(--w10)}
.dlx[hidden]{display:none}
/* 进度条用原生 <progress>：读屏自带 progressbar，不写 value 就是不定长态。
)HTML") + QString::fromUtf8(R"HTML(   自绘只换轨道和填充；溢出裁切是给不定长那段滑动用的。 */
#dlBar{display:block;width:100%;height:3px;margin-top:7px;border-radius:2px;
  appearance:none;border:0 solid;overflow:hidden;overflow:clip;
  background:var(--w18)}
#dlBar::-webkit-progress-bar{background:transparent}
#dlBar::-webkit-progress-value{background:var(--accent);border-radius:2px;
  transition:inline-size .2s linear;animation:var(--dl-anim,none)}
#dlBar::-moz-progress-bar{background:var(--accent);border-radius:2px}
#dlBar:indeterminate{--dl-anim:dl-indet 1.4s linear infinite}
/* 不定长（探活 / 等浏览器接手）：一段 30% 宽的填充从左滑到右。位移用
   transform 的百分比——按填充自身宽度算，500%×30%＝150% 轨道宽，正好滑出去。
   不用 cqi / translate 属性：荣耀、百度浏览器的内核是 Chrome 97，认不得这两个。 */
@keyframes dl-indet{from,to{inline-size:30%;width:30%;margin-right:auto}
  from{transform:translateX(-100%)}to{transform:translateX(500%)}}
/* 只给读屏的播报位（下载完成 / 取消）：浮层 hidden 时它的子树不在无障碍树里，
   所以要放在浮层外面常驻。 */
.sr{position:absolute;width:1px;height:1px;margin:-1px;padding:0;border:0;
  overflow:hidden;clip-path:inset(50%);white-space:nowrap}
@keyframes bump{0%{transform:scale(1)}45%{transform:scale(1.32)}100%{transform:scale(1)}}
 #tabCount.bump{animation:bump .3s ease}
 @media(prefers-reduced-motion:reduce){
  .face,.chk,.hint,#toast,#batchBar,.cnotice,.csend,.cbox,#dlHud,.aico{
   transition-duration:.01ms !important;animation-duration:.01ms !important}
  .chk.pop,#tabCount.bump,.dload::before,.cnotice{animation:none !important}
  /* 不定长的滑动段不能关（关了 Chromium 里填充宽度归零），只放慢。特指度要
     压得过上面带 :indeterminate 的那条。 */
  #dlBar:indeterminate{--dl-anim:dl-indet 9s linear infinite}
 }
 .btn{min-height:44px;border:1px solid var(--w18);background:var(--w6);
   color:var(--text-dim);font-size:14px;border-radius:10px;padding:8px 14px}
 .btn:active{background:var(--w10)}
 .btn.primary{background:var(--accent);border-color:transparent;
   color:var(--on-accent);font-weight:600}
 .btn.primary:active{background:var(--accent-hover)}
 .btn.warn{color:var(--warn);border-color:var(--w30)}
 .btn:disabled{opacity:.5}
 /* 聊天页：点卡片进入，打开即最新记录，旧记录上翻按页加载。
    Agent 回复平铺全文（长代码/长文不用气泡挤宽度），「我」的话保留右侧气泡。 */
 #pchat{padding:0 14px}
 .chathead{flex:0 0 auto;display:flex;align-items:center;gap:8px;padding:4px 0 8px}
 .chathead .btn{min-height:40px;padding:6px 12px;flex:0 0 auto}
 /* 返回键只留箭头图标（不写「待办/派发」文字），直接复用 .cicobtn：和右侧
    文件按钮同规格 18px 图标 / 无边框透明底，一行里左右对称。
    顶栏这两颗把容器收窄到 28 宽（高仍 36 保触控），图标两侧留白 9→5，
    箭头不显得悬空。只作用于 .chathead，输入区的附件按钮不受影响。
    语义放在 aria-label 里，renderChatFrame 只改 aria-label。 */
 /* 顶栏图标统一 32×32 / SVG 16：原来只盖了宽度，高度还是 36 的默认值，
    刷新/文件夹变成 28×36 的竖长条（2026-11-19 用户指出偏大）。 */
 .chathead .cicobtn{width:32px;height:32px;border-radius:9px}
 .chathead .cicobtn svg{width:16px;height:16px}
 .chtitles{flex:1;min-width:0}
 .chtitles .name{font-weight:700;font-size:16px;overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap}
 .chtitles .where{font-size:12px;color:var(--muted2);margin-top:1px;overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap}
 .chatwrap{flex:1 1 auto;min-height:0;position:relative}
 .chatlist{position:absolute;inset:0;overflow-y:auto;scrollbar-width:none;
   display:flex;flex-direction:column;gap:10px;padding:10px 2px;
   -webkit-overflow-scrolling:touch}
 .chatlist::-webkit-scrollbar{width:0;height:0}
 .bub{flex:0 0 auto}
 .bub.user{align-self:flex-end;max-width:86%;padding:9px 12px;border-radius:13px;
   font-size:14px;line-height:1.6;white-space:pre-wrap;word-break:break-word;
   background:var(--a26);border:1px solid var(--a64);color:var(--text)}
 .bub.assistant{align-self:stretch;max-width:100%;padding:2px 2px;
   font-size:14px;line-height:1.65;white-space:pre-wrap;word-break:break-word;
   color:var(--text-soft)}
 .bub .who{display:block;font-weight:600;font-size:11px;color:var(--muted);
   margin-bottom:2px}
 /* 系统信息行：工具调用耗时 / 后台任务完成。不是对话，别抢气泡的视觉重量。 */
 .bubsys{flex:0 0 auto;align-self:stretch;display:flex;align-items:baseline;gap:8px;
   padding:2px 2px 2px 8px;border-left:2px solid var(--w14);
   font-size:12px;line-height:1.5;color:var(--muted)}
 .bubsys .t{flex:1;min-width:0;word-break:break-word}
 .bubsys .bt{flex:0 0 auto;color:var(--faint);font-size:11px}
 /* 底部实时行：还在跑——呼吸点 + 主色竖线，跟历史系统信息区分开。 */
 .bublive{border-left-color:var(--accent);color:var(--text-soft)}
 .bublive .dot{flex:0 0 auto;width:6px;height:6px;border-radius:50%;
   background:var(--accent);align-self:center;animation:bublive 1.6s ease-in-out infinite}
 @keyframes bublive{0%,100%{opacity:.35}50%{opacity:1}}
 /* Agent 产出的文件条：气泡下方一行一个，右侧「下载到手机」。 */
 .bubfiles{display:flex;flex-direction:column;gap:6px;margin-top:8px;
   white-space:normal}
 .bubfile{display:flex;align-items:center;gap:8px;padding:8px 10px;
   border-radius:10px;background:var(--w6);border:1px solid var(--w14);
   text-decoration:none;color:var(--text);font-size:13px;min-height:44px}
 .bubfile:active{background:var(--w10)}
 .bubfile .ic{flex:0 0 auto;display:flex;color:var(--muted)}
 .bubfile .ic svg{width:16px;height:16px;display:block}
 .bubfile b{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap;font-weight:500}
 .bubfile .dl{flex:0 0 auto;color:var(--accent);font-size:12px;font-weight:600}
 /* 用户气泡里的附件：图片给缩略图，其它给文件条（正文里的路径行已摘掉）。 */
 .bubatts{display:flex;flex-wrap:wrap;gap:6px;margin-top:6px;white-space:normal}
 .bubatt{display:flex;align-items:center;gap:7px;padding:7px 10px;
   border-radius:10px;background:var(--w10);border:1px solid var(--w14);
   text-decoration:none;color:var(--text);font-size:12px;min-height:40px;
   max-width:100%}
 .bubatt img{display:block;width:96px;height:96px;object-fit:cover;
   border-radius:8px}
 .bubatt.img{padding:0;border:none;background:transparent;min-height:0}
 .bubatt .ic{flex:0 0 auto;display:flex;color:var(--muted)}
 .bubatt .ic svg{width:15px;height:15px;display:block}
 .bubatt b{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap;font-weight:500}
 .bubatt .dl{flex:0 0 auto;color:var(--accent);font-size:12px;font-weight:600}
 /* 图片查看器（用户 2026-11-22）：对话里的图点一下是「看」，
    不再直接落盘；下载收到浮层里的「保存到手机」。
    黑底 + 居中缩放，点背景/叉关闭；层级高于聊天页面任何浮层。 */
 /* 层级要足够高：頂栏/tabbar/输入框都在它下面。
    实测 z-index:90 不够——页面顶栏会浮在遮罩上面，
    字直接压在黑底上看得见（用户截图里那一行）。 */
 .imgview{position:fixed;inset:0;z-index:2147483000;
   background:#070a0f;
   display:flex;flex-direction:column;overscroll-behavior:contain}
 .imgview[hidden]{display:none !important}
 .imgview .ivbar{flex:0 0 auto;display:flex;align-items:center;gap:10px;
   padding:calc(env(safe-area-inset-top,0px) + 12px) 14px 10px;
   color:#eef2f8;font-size:13px}
 .imgview .ivname{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap;color:#eef2f8;opacity:.9}
 .imgview .ivbtn{flex:0 0 auto;border:1px solid rgba(255,255,255,.26);
   background:rgba(255,255,255,.10);color:#eef2f8;font-family:inherit;
   font-size:13px;padding:7px 13px;border-radius:9px}
 .imgview .ivbtn:active{background:rgba(255,255,255,.2)}
 .imgview .ivstage{flex:1 1 auto;min-height:0;display:flex;align-items:center;
   justify-content:center;padding:4px 10px calc(env(safe-area-inset-bottom,0px) + 18px);
   overflow:auto}
 .imgview .ivstage img{max-width:100%;max-height:100%;object-fit:contain;
   border-radius:6px;display:block}
 .imgview .iverr{color:#eef2f8;opacity:.8;font-size:13px;text-align:center;
   line-height:1.7;padding:0 20px}
 .bub .bt{display:block;font-size:11px;color:var(--muted2);margin-top:4px}
 .reqcard{flex:0 0 auto;align-self:stretch;margin:6px 0;padding:10px 12px;
   border-radius:12px;background:var(--w8);border:1px solid var(--a64)}
 .reqbtn{display:block;width:100%;text-align:left;margin:4px 0;padding:9px 10px;
   border-radius:9px;border:1px solid var(--a36);background:transparent;
   font-size:13px;color:var(--text);min-height:38px}
 .reqbtn.on{border-color:var(--accent);background:var(--a26)}
 .reqcustom{display:block;width:100%;box-sizing:border-box;margin:4px 0;
   padding:9px 10px;border-radius:9px;border:1px solid var(--a36);
   background:transparent;font-size:13px;color:var(--text);min-height:38px}
 .reqsend{margin-top:6px}
 .reqrow{display:flex;gap:8px;margin-top:6px}
 .reqrow .reqbtn{flex:1;width:auto;text-align:center}
 .reqstate{font-size:12px;color:var(--muted);margin-top:4px}
 .reqhead{font-weight:600;font-size:13px;color:var(--text);margin-bottom:4px}
 .reqreason{font-size:12px;color:var(--text-soft);white-space:pre-wrap;
   word-break:break-word;margin-bottom:4px}
 .reqq{margin:4px 0}
 .reqqt{font-size:13px;color:var(--text);white-space:pre-wrap;word-break:break-word}
 .reqopt{font-size:12px;color:var(--text-soft);padding:1px 0 1px 8px}
 .reqhint{font-size:11px;color:var(--muted2);margin-top:6px}
 .chatload{align-self:center;font-size:12px;color:var(--muted2);padding:4px;
   flex:0 0 auto}
 .chatempty{flex:1;display:flex;align-items:center;justify-content:center;
   color:var(--muted);font-size:14px;text-align:center;padding:24px;
   line-height:1.7;white-space:pre-line}
 /* 底部输入区重构（2026-11-18，与桌面端同款）：composer 卡片——状态行
    （notice）在上，输入卡在下；textarea 多行自增高，附件/模型/发送收进卡内
    底行。左右留白 + 安全区，防圆角/手势条裁切；输入 16px 防 iOS 聚焦放大。 */
 /* 底部留白：12→16px（含安全区）。原来 12px 在全面屏上仍显得贴底，
    与桌面端对齐成 16（用户 2026-11-18：留个空隙有呼吸感）。 */
 .chatfoot{position:relative;padding:8px 0 calc(16px + env(safe-area-inset-bottom))}
 .cbar{display:flex;align-items:center;gap:8px}
 .cbar[hidden]{display:none !important}
 .cnotice{flex:1;min-width:0;font-size:12.5px;color:var(--text-dim);
   line-height:1.5;word-break:break-word;white-space:pre-wrap;padding:7px 10px;
   border-radius:10px;background:var(--w6);border:1px solid var(--w14);
   animation:crise .18s ease}
 .cnotice.good{color:var(--ok);border-color:var(--a64);background:var(--a26)}
 .cnotice.bad{color:var(--warn);border-color:var(--w30)}
 .cbox{display:flex;flex-direction:column;gap:2px;margin-top:6px;
   padding:4px 8px 6px;border-radius:16px;border:1px solid var(--w14);
   background:var(--w6);transition:border-color .14s ease,background .14s ease}
 .cbox:focus-within{border-color:var(--a64);background:var(--w8)}
 .cbox textarea{width:100%;box-sizing:border-box;min-height:44px;max-height:150px;
   overflow-y:auto;scrollbar-width:none;resize:none;border:none;outline:none;
   background:transparent;font-size:16px;line-height:1.5;color:var(--text);
   font-family:inherit;padding:10px 4px 0;display:block}
 .cbox textarea::-webkit-scrollbar{width:0;height:0}
  .cbox textarea::placeholder{color:var(--muted2)}
  .cbox textarea:disabled{color:var(--faint)}
  /* 输入框上沿的快捷条：权限档位 + / 命令与技能。单行横滑（不露滚动条）。 */
  .ctools{display:flex;align-items:center;gap:6px;padding:6px 2px 0;
    overflow-x:auto;scrollbar-width:none}
  .ctools[hidden]{display:none !important}
  .ctools::-webkit-scrollbar{width:0;height:0}
  .ctool{flex:0 0 auto;display:inline-flex;align-items:center;gap:5px;
    min-height:30px;padding:2px 9px;border-radius:9px;border:1px solid var(--w14);
    background:var(--w6);color:var(--text-dim);font-family:inherit;font-size:12px;
    white-space:nowrap}
  .ctool b{font-weight:600;color:var(--text)}
  .ctool .caret{font-size:10px;color:var(--muted)}
  .ctool:active{background:var(--w10)}
  /* 附件条：chip 横排，超出横向滚动（隐藏滚动条，UI 约定）；图片给缩略图。
    上传中单独一行细进度条 + 文件名，多选时串行一个个传。 */
 .catts{display:flex;gap:6px;overflow-x:auto;scrollbar-width:none;
   padding:1px 0 2px}
 .catts[hidden]{display:none !important}
 .catts::-webkit-scrollbar{width:0;height:0}
 .catt{flex:0 0 auto;display:flex;align-items:center;gap:6px;max-width:230px;
   padding:4px 5px 4px 4px;border-radius:9px;background:var(--w10);
   border:1px solid var(--w14)}
 .catt img{width:26px;height:26px;object-fit:cover;border-radius:6px;
   flex:0 0 auto;display:block}
 .catt .ic{width:26px;height:26px;display:flex;align-items:center;
   justify-content:center;border-radius:6px;background:var(--w8);
   color:var(--text-dim);flex:0 0 auto}
 .catt .ic svg{width:14px;height:14px;display:block}
 .catt b{font-weight:400;font-size:12px;overflow:hidden;
   text-overflow:ellipsis;white-space:nowrap;min-width:0}
 .catt i{font-style:normal;font-size:10.5px;color:var(--muted2);
   flex:0 0 auto}
 .catt .x{flex:0 0 auto;width:20px;height:20px;border:none;background:transparent;
   color:var(--muted2);font-size:15px;line-height:1;cursor:pointer;padding:0;
   font-family:inherit;border-radius:50%}
)HTML") + QString::fromUtf8(R"HTML( .catt .x:active{background:var(--w14);color:var(--text)}
 .cup{display:flex;align-items:center;gap:8px;padding:4px 2px 1px}
 .cup[hidden]{display:none !important}
 .cupbar{flex:1;min-width:0;height:3px;border-radius:2px;background:var(--w10);
   overflow:hidden}
 .cupbar i{display:block;height:100%;width:0;border-radius:2px;
   background:var(--accent);transition:width .12s linear}
 .cup span{flex:0 0 auto;max-width:62%;font-size:11px;color:var(--muted2);
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .crow{display:flex;align-items:center;gap:4px;flex-wrap:nowrap}
 .cicobtn{flex:0 0 auto;width:36px;height:36px;display:flex;align-items:center;
   justify-content:center;border:none;border-radius:10px;background:transparent;
   color:var(--text-dim);cursor:pointer}
 .cicobtn svg{width:18px;height:18px;display:block;pointer-events:none}
 .cicobtn:active{background:var(--w10)}
 .cicobtn:disabled{color:var(--faint)}
)HTML") + QString::fromUtf8(R"HTML( .cchars{font-size:11px;color:var(--muted2);flex:0 0 auto;margin-left:2px;
   font-variant-numeric:tabular-nums}
 .cchars.warn{color:var(--pending)}
 .cchars.over{color:var(--danger)}
 .csend{flex:0 0 auto;margin-left:auto;display:inline-flex;align-items:center;
   justify-content:center;border:none;border-radius:50%;width:36px;height:36px;
   padding:0;cursor:pointer;color:var(--on-accent);background:var(--accent);
   transition:background .12s ease,opacity .12s ease}
 .csend svg{width:15px;height:15px;display:block;pointer-events:none}
 .csend svg.cspin{animation:cspin .8s linear infinite}
 @keyframes cspin{to{transform:rotate(360deg)}}
 .csend:active{background:var(--accent-hover)}
 .csend:disabled{background:var(--w10);color:var(--faint)}
 /* 运行中：同一颗键变「停止生成」（实心方块 + 危险色描边，不抢眼但认得出来） */
 .csend.stopmode{background:var(--w10);color:var(--danger);
   box-shadow:inset 0 0 0 1.5px var(--danger)}
 .csend.stopmode svg{width:13px;height:13px}
 @keyframes crise{from{opacity:0;transform:translateY(3px)}to{opacity:1;
   transform:none}}
 /* 模型选择（对齐 ZCode remote v4）：输入行灰底胶囊「选择模型 ⌄」/
   「模型名 档位 ⌄」；上浮面板一级＝‹ 上一步灰条 + 供应商行（立方体图标+
   名+API 徽标+当前 ✓）+ 底部「管理模型」，二级＝供应商头行 +「模型」分组
   + 模型行 + 思考强度（绿蓝渐变滑杆，最左档＝跟随会话）。 */
 .modelchip{flex:0 0 auto;max-width:44%;min-height:36px;display:flex;
   align-items:center;gap:5px;font-size:13px;color:var(--text-dim);
   background:transparent;border:none;border-radius:10px;padding:6px 8px;
   font-family:inherit;overflow:hidden;cursor:pointer}
 .modelchip:active{background:var(--w10);color:var(--text)}
 .modelchip b{font-weight:400;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap}
 .modelchip .lvl{flex:0 0 auto;color:var(--muted)}
 .modelchip .caret{flex:0 0 auto;color:var(--muted);display:inline-flex;
   align-items:center}
 .modelchip .caret svg{width:12px;height:12px;display:block}
 /* 面板必须实心：美术主题的 card.bg 是半透明，直接当背景会透出底下聊天气泡
    （用户 2026-11-18 反馈"切换模型背景透明的看不清"）。实色由 applyTheme 算
    完直接写内联样式；这里只是首帧兜底。别加 backdrop-filter、也别用
    overflow:hidden 裁圆角——两者都会在 WebView2 上把整块渲染成洋红。 */
 .mpanel{position:absolute;left:0;right:0;bottom:calc(100% + 8px);z-index:30;
   background:#fff;
   border:1px solid var(--w14);border-radius:14px;
   box-shadow:0 12px 32px rgba(15,23,42,.18)}
 .mpback{display:block;width:100%;text-align:left;background:var(--w8);
   border:none;border-bottom:1px solid var(--w10);color:var(--text);
   font-size:14px;padding:12px 14px;font-family:inherit}
 .fpsec{padding:8px 14px 4px;font-size:11px;font-weight:600;color:var(--muted);
   letter-spacing:.02em}
 .fdir{display:block;font-size:10px;color:var(--muted);font-weight:400;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap;font-style:normal;
   margin-top:1px}
 .mplist{max-height:300px;overflow-y:auto;scrollbar-width:none}
 .mplist::-webkit-scrollbar{display:none}
 .mprow{width:100%;display:flex;align-items:center;gap:10px;padding:13px 14px;
   background:none;border:none;border-bottom:1px solid var(--w6);
   font-size:15px;color:var(--text);text-align:left;font-family:inherit}
 .mprow:last-child{border-bottom:none}
 .mprow .mpico{flex:0 0 auto;color:var(--muted);display:flex;align-items:center}
  .mprow .mpname{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;
    white-space:nowrap}
   .mprow .mpname .mpdesc{font-size:11px;line-height:1.55;color:var(--muted2);
     margin-top:2px;white-space:normal;word-break:break-word;font-weight:400}
  /* / 命令与技能菜单：名称 + 描述压成单行（描述超长省略），别让技能那几百字
     描述把列表撑成一大屏。 */
  .mprow.oneline{padding:11px 14px}
  .mprow.oneline .mpname{display:flex;align-items:baseline;gap:8px;min-width:0}
  .mprow.oneline .mpname b{flex:0 0 auto}
  .mprow.oneline .mpname .badge{flex:0 0 auto;margin-left:0}
  .mprow.oneline .mpname .mpdesc{flex:1 1 auto;min-width:0;font-size:12px;
    line-height:1.5;color:var(--muted2);margin-top:0;font-weight:400;
    white-space:nowrap;overflow:hidden;text-overflow:ellipsis;word-break:normal}
 .badge{font-size:11px;color:var(--muted);background:var(--w8);
   border-radius:6px;padding:2px 7px}
 .mprow .check{flex:0 0 auto;color:var(--muted)}
 .mprow .fwd{flex:0 0 auto;color:var(--muted)}
 .mpsec{padding:10px 14px 2px;font-size:12px;color:var(--muted)}
 .mpfoot{padding:12px 14px;border-top:1px solid var(--w10);
   font-size:14px;color:var(--text)}
 .mpcommit{display:block;width:100%;padding:12px 14px;border:0;
   border-top:1px solid var(--w10);background:var(--w8);color:var(--text);
   font-family:inherit;font-size:14px;text-align:left}
 .mpcommit[hidden]{display:none}
 /* 「电脑上的文件」面板：复用 mpanel 的上浮壳，行改成可点下载的 <a>。 */
 .fphead{display:flex;align-items:center;gap:8px;padding:11px 14px;
   background:var(--w8);border-bottom:1px solid var(--w10);
   font-size:14px;color:var(--text)}
 .fphead b{font-weight:600}
 .fphead span{color:var(--muted2);font-size:12px;margin-right:auto;
   font-variant-numeric:tabular-nums}
 .fphead .fpx{flex:0 0 auto;width:24px;height:24px;border:none;
   border-radius:50%;background:transparent;color:var(--muted2);
   font-size:17px;line-height:1;padding:0;font-family:inherit}
 .fphead .fpx:active{background:var(--w14);color:var(--text)}
 .fempty{padding:24px 18px;text-align:center;color:var(--muted2);
   font-size:13px;line-height:1.75;white-space:pre-line}
 .frow{text-decoration:none;color:var(--text)}
 .frow:active{background:var(--w6)}
 .frow .mpico svg{width:16px;height:16px;display:block}
 .fsize{flex:0 0 auto;font-size:11.5px;color:var(--muted2);
   font-variant-numeric:tabular-nums}
 .mpfoot[hidden]{display:none}
 .mpthought{padding:12px 14px;border-top:1px solid var(--w10)}
 .mpthought[hidden]{display:none}
 .mpthought .trow{display:flex;align-items:center;gap:6px;margin-bottom:8px;
   font-size:13px;color:var(--muted)}
 .mpthought .trow .tkey{flex:1}
 .mpthought .trow b{color:var(--text);font-weight:600}
 .mpchips{display:flex;flex-wrap:wrap;gap:6px}
 .mpchip{min-height:32px;padding:4px 11px;border-radius:9px;
   border:1px solid var(--w14);background:var(--w6);color:var(--text-dim);
   font-family:inherit;font-size:12.5px}
 .mpchip.on{border-color:var(--a64);background:var(--a26);color:var(--accent);
   font-weight:600}
 .newpill{position:absolute;left:50%;transform:translateX(-50%);bottom:10px;
   border:1px solid var(--a64);background:var(--accent);color:var(--on-accent);
   font-size:13px;font-weight:600;border-radius:14px;padding:6px 14px}
 .empty{flex:1;display:flex;flex-direction:column;align-items:center;
   justify-content:center;gap:8px;padding:40px 24px;text-align:center}
 .empty h3{margin:0;font-size:16px}
 .empty p{margin:0;font-size:13px;color:var(--muted);line-height:1.7}
 /* 派发页：选 Agent → 按项目看会话 → 进聊天记录再派活 */
 .dispatchhead{flex:0 0 auto;display:flex;align-items:flex-start;gap:10px;
   padding:2px 14px 7px}
 .dheadtext{flex:1;min-width:0}
 .dtitle{margin:0;font-size:17px;line-height:1.35}
 .dsub{margin:3px 0 0;font-size:11.5px;line-height:1.5;color:var(--muted2)}
 #sessRefresh{flex:0 0 auto;min-height:44px;padding:0 4px;border:0;
   background:transparent;color:var(--accent);font-size:12.5px;font-weight:600}
 #sessRefresh:disabled{opacity:.45}
 #agentChips{flex:0 0 auto;display:flex;flex-wrap:nowrap;align-items:flex-start;
   gap:8px;padding:6px 14px 9px;overflow-x:auto;overflow-y:hidden;scrollbar-width:none}
 #agentChips::-webkit-scrollbar{display:none;width:0;height:0}
 #agentEditBtn{flex:0 0 auto;min-height:44px;padding:0 4px;border:0;
   background:transparent;color:var(--accent);font-family:inherit;
   font-size:12.5px;font-weight:600}
 #agentEditBtn.on{font-weight:700}
 #agentEditBtn[hidden]{display:none !important}
 .ag-item{position:relative;flex:0 0 64px;width:64px;padding:2px 0 0;border:0;
   background:transparent;display:flex;flex-direction:column;align-items:center;
   font-family:inherit;color:var(--text-dim);-webkit-tap-highlight-color:transparent}
 .ag-circle{position:relative;width:44px;height:44px;border-radius:50%;box-sizing:border-box;
   border:2px solid transparent;display:flex;align-items:center;justify-content:center;
   color:#fff;font-weight:700;font-size:15px;box-shadow:none;
   transition:border-color .15s ease,transform .15s ease}
 .ag-item:active .ag-circle{transform:scale(.93)}
 .ag-img{position:absolute;inset:0;width:100%;height:100%;border-radius:50%;
   object-fit:cover;display:block;background:var(--surface)}
 .ag-name{max-width:64px;margin-top:4px;font-size:10px;line-height:13px;
   color:var(--muted);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .ag-item.on .ag-circle{border-color:var(--accent)}
 .ag-item.on .ag-name{color:var(--accent);font-weight:600}
 .ag-badge{position:absolute;top:1px;left:3px;width:18px;height:18px;border-radius:50%;
   display:flex;align-items:center;justify-content:center;font-size:13px;font-weight:700;
   line-height:1;color:#fff;box-shadow:0 1px 4px rgba(0,0,0,.22);z-index:2;pointer-events:none}
 .ag-badge.rm{background:var(--danger)}
 .ag-badge.add{background:var(--ok)}
 .ag-hidden .ag-circle{opacity:.5}
 .ag-hidden .ag-name{color:var(--faint)}
 .ag-sep{flex:0 0 auto;align-self:center;width:1px;height:36px;background:var(--w14);margin:4px 2px}
 .ag-tool-btn{flex:0 0 auto;align-self:center;min-height:36px;margin:4px 2px 0 4px;
   padding:0 11px;border-radius:10px;border:1px solid var(--a64);background:var(--a26);
   color:var(--accent);font-family:inherit;font-size:11.5px;font-weight:600;white-space:nowrap}
 #agUndoBar{position:fixed;left:16px;right:16px;z-index:2147483001;
   bottom:calc(74px + env(safe-area-inset-bottom));display:flex;align-items:center;
   gap:10px;padding:10px 12px;border-radius:14px;background:var(--panel,var(--surface));
   border:1px solid var(--w18);box-shadow:0 10px 28px rgba(0,0,0,.2);color:var(--text);font-size:12.5px}
 #agUndoBar[hidden]{display:none !important}
 #agUndoTxt{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 #agUndoBtn{flex:0 0 auto;border:0;background:var(--a26);color:var(--accent);font-weight:600;
   font-size:12.5px;border-radius:8px;padding:6px 12px;font-family:inherit}
 #agUndoClose{flex:0 0 auto;border:0;background:transparent;color:var(--muted);font-size:16px;padding:2px 6px}
 .chip{flex:0 0 auto;display:flex;align-items:center;gap:6px;min-height:40px;
   padding:0 12px;border-radius:12px;border:1px solid var(--w14);
   background:var(--w6);color:var(--text-dim);font-size:13px}
 .chip .st{width:6px;height:6px;border-radius:50%;background:var(--faint)}
 .chip .st.on{background:var(--ok)}
 .chip .n{font-size:11px;color:var(--faint)}
 .chip.on{border-color:var(--a64);background:var(--a26);color:var(--accent);
   font-weight:600}
 .chip.on .n{color:var(--accent)}
 .chip.ghostchip{border-style:dashed;opacity:.75}
 #sessList{padding:0 14px 14px}
 .projgroup{margin:0}
 .projhead{display:flex;align-items:center;gap:6px;width:100%;min-height:40px;
   margin:0;padding:6px 2px;border:0;background:transparent;
   font-size:11px;font-weight:600;color:var(--muted2);letter-spacing:.02em;
   text-align:left}
 .projhead:active{opacity:.7}
 .projchev{flex:0 0 auto;font-size:14px;line-height:1;color:var(--faint);
   transform:rotate(90deg);transition:transform .18s ease}
 .projgroup.closed .projchev{transform:rotate(0deg)}
 .projlabel{flex:0 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap}
 .projarch{flex:0 0 auto;font-size:9.5px;font-weight:600;color:var(--warn);
   background:var(--w6);border:1px solid var(--w14);border-radius:7px;
   padding:0 5px;line-height:1.5}
 .projcount{margin-left:auto;flex:0 0 auto;font-size:10px;font-weight:600;
   color:var(--faint);background:var(--w6);border-radius:8px;padding:1px 6px}
 .projbody[hidden]{display:none}
 /* 已归档在列表底部单独成区：分隔线隔开、整区默认收起，不跟活跃项目混排。 */
 .arcsec{margin-top:10px;border-top:1px solid var(--w14)}
 .archead{display:flex;align-items:center;gap:6px;width:100%;min-height:44px;
   margin:0;padding:8px 2px;border:0;background:transparent;font-size:11px;
   font-weight:600;color:var(--muted);letter-spacing:.02em;text-align:left}
 .archead:active{opacity:.7}
 .arcchev{flex:0 0 auto;font-size:14px;line-height:1;color:var(--faint);
   transform:rotate(90deg);transition:transform .18s ease}
 .arcsec.closed .arcchev{transform:rotate(0deg)}
 .arcname{flex:0 0 auto}
 .arccount{flex:0 0 auto;font-size:10px;font-weight:600;color:var(--faint);
   background:var(--w6);border-radius:8px;padding:1px 6px}
 .arcbody[hidden]{display:none}
 .arcbody .projhead{color:var(--muted)}
 .sescard{display:flex;align-items:center;gap:8px;margin-bottom:7px;
   touch-action:manipulation;padding:11px 11px 11px 13px;border-radius:13px;
   border:1px solid var(--w14);
   background:linear-gradient(180deg,var(--surface),var(--surface2));
   box-shadow:0 1px 2px var(--w6);transition:background .14s,border-color .14s}
 .sescard:active{background:var(--w8);border-color:var(--a36)}
 .sescard.readonly{opacity:.82}
 .sesmain{flex:1;min-width:0}
 .sestop{display:flex;align-items:center;gap:6px;min-width:0}
 .sestitle{flex:1;min-width:0;font-size:14.5px;font-weight:600;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .sesbadge{flex:0 0 auto;font-size:10.5px;padding:1px 6px;border-radius:9px;
   background:var(--w6);color:var(--muted2)}
 .sesmeta{display:flex;align-items:center;gap:7px;margin-top:4px;
   font-size:11.5px;color:var(--muted2);min-width:0}
 .sesproj{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap}
 .sestime,.sesread{flex:0 0 auto;color:var(--faint)}
 .sestime{color:var(--muted2)}
 .sesread{color:var(--warn)}
 .searrow{flex:0 0 auto;font-size:20px;line-height:1;color:var(--faint)}
 .dempty{flex:1;display:flex;align-items:center;justify-content:center;
   flex-direction:column;gap:8px;padding:34px 24px;text-align:center}
)HTML") + QString::fromUtf8(R"HTML( .dempty h3{margin:0;font-size:15px}
 .dempty p{margin:0;font-size:12.5px;line-height:1.7;color:var(--muted)}
 .dload{display:flex;align-items:center;justify-content:center;gap:8px;
   padding:30px 0;color:var(--muted2);font-size:13px}
 .dload::before{content:'';width:12px;height:12px;border-radius:50%;
   border:2px solid var(--w18);border-top-color:var(--accent);
   animation:spin .8s linear infinite}
 @keyframes spin{to{transform:rotate(360deg)}}
 /* 应用页：手机桌面式四列网格 —— 图标直接落在页面底上（不加底板），下面跟
    应用名；没装的图标/名字减淡且不可点，非默认态给个小徽标（网址/没装）。
    标题/说明/底部汇总与开关仍只在电脑端画；删除/隐藏不常驻显示，进编辑态
    后图标右上角出现红色 ×，点卡不启动。 */
 #appsBody{padding:2px 12px 18px}
 #appsGrid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));
   column-gap:6px;row-gap:14px;padding:6px 0 4px}
 @media(min-width:620px){
  #appsGrid{grid-template-columns:repeat(6,minmax(0,1fr));max-width:640px;
    margin:0 auto}
 }
 .appcard{position:relative;display:flex;flex-direction:column;align-items:center;
   gap:6px;padding:2px 2px 0;border:0;background:transparent;cursor:default;
   min-width:0;-webkit-user-select:none;user-select:none;-webkit-touch-callout:none}
 .appcard.on{cursor:pointer}
 .appcard .aico{width:60px;height:60px;display:flex;
   align-items:center;justify-content:center;transition:transform .12s ease}
 .appcard .aico img{width:52px;height:52px;display:block;border-radius:13px;
   object-fit:contain}
 .appcard.on:active .aico{transform:scale(.92)}
 .appcard:not(.on) .aico img{opacity:.42;filter:grayscale(.35)}
 .appcard .aname{font-size:11.5px;color:var(--text);font-weight:600;
   text-align:center;line-height:1.3;word-break:break-word;
   display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;
   overflow:hidden;max-width:100%}
 .appcard:not(.on) .aname{color:var(--muted2)}
 .appcard .abadge{font-size:9px;color:var(--muted2);line-height:1.4;
   background:var(--w6);border:1px solid var(--w14);border-radius:6px;
   padding:1px 5px;max-width:100%;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap;margin-top:-2px}
 .appcard .abadge.accent{color:var(--accent);background:var(--a26);
   border-color:var(--a64)}
 .appcard .abadge.miss{color:var(--warn);border-color:var(--w30)}
 .appcard.editing .aico{transition:none}
 .appcard.editing.on:active .aico{transform:none}
 .appcard .adel{position:absolute;top:-3px;right:calc(50% - 38px);width:24px;
   height:24px;border-radius:50%;border:2px solid var(--bg);
   background:var(--danger);color:var(--on-accent);font-size:13px;font-weight:700;
   line-height:1;display:flex;align-items:center;justify-content:center;padding:0;
   box-shadow:0 1px 4px var(--w30)}
 .appcard .adel::after{content:'';position:absolute;inset:-8px;border-radius:50%}
)HTML") + QString::fromUtf8(R"HTML( .appcard .adel:active{opacity:.8}
 /* 应用页编辑：工具条 + 添加/移除弹层。三个次级图标动作与主色「＋」收进
    同一枚胶囊（不再四个方框并排），整体靠右；颜色走主题 token；弹层和
    来源列表各自内部滚，不出现可见滚动条。 */
 #papps .apbar{flex:0 0 auto;display:flex;align-items:center;
   justify-content:flex-end;gap:8px;padding:8px 12px 2px}
 .apbar .apgroup{display:flex;align-items:center;gap:2px;padding:4px;
   border:1px solid var(--w14);border-radius:16px;
   background:linear-gradient(180deg,var(--surface),var(--surface2));
   box-shadow:0 1px 2px var(--w6)}
 .apbar .hbtn{flex:0 0 auto;width:44px;height:44px;min-height:44px;padding:0;
   display:inline-flex;align-items:center;justify-content:center;
   border-radius:12px;border:0;background:transparent;color:var(--muted2)}
 .apbar .hbtn svg{width:21px;height:21px;display:block;pointer-events:none}
 .apbar .hbtn.apedit svg{width:23px;height:23px}
)HTML") + QString::fromUtf8(R"HTML( .apbar .hbtn:active{background:var(--w10)}
 .apbar .hbtn[hidden]{display:none !important}
 .apbar .hbtn.apadd{margin-left:2px;background:var(--accent);
   color:var(--on-accent)}
 .apbar .hbtn.apadd:active{background:var(--accent-hover)}
 .apbar .hbtn.apedit.on{background:var(--a26);color:var(--accent)}
 .apmask{position:fixed;inset:0;z-index:2147483000;background:rgba(0,0,0,.5);
   display:flex;align-items:flex-end;justify-content:center;padding:10px}
 .apbox{width:100%;max-width:520px;max-height:88dvh;display:flex;flex-direction:column;
   gap:8px;padding:12px 14px;border-radius:16px;border:1px solid var(--w18);
   background:var(--panel,var(--surface));
   box-shadow:0 12px 34px var(--w18)}
 .aphead{flex:0 0 auto;display:flex;align-items:center;gap:8px;
   min-height:28px;font-size:15px;color:var(--text)}
 .apx{margin-left:auto;min-width:36px;min-height:36px;border:0;border-radius:10px;
   background:transparent;color:var(--muted);font-size:20px;line-height:1}
 .apx:active{background:var(--w10)}
 .apbody{flex:1 1 auto;min-height:0;display:flex;flex-direction:column;gap:7px;
   overflow-y:auto;scrollbar-width:none;-webkit-overflow-scrolling:touch}
 .apbody::-webkit-scrollbar{width:0;height:0}
 .apsrcbar{display:flex;align-items:center;gap:7px;min-width:0}
 .aptabs{display:inline-flex;align-items:center;gap:2px;padding:2px;
   border:1px solid var(--w14);border-radius:10px;background:var(--w6);
   flex:0 0 auto}
 .aptab{border:0;background:transparent;color:var(--muted);font-size:12px;
   border-radius:8px;padding:7px 8px;font-family:inherit;white-space:nowrap;
   display:inline-flex;align-items:center;gap:4px}
 .aptab.on{background:var(--a26);color:var(--accent);font-weight:600}
 .aptab .apcount{font-size:9px;color:var(--faint);font-weight:400;
   font-variant-numeric:tabular-nums}
 .aptab.on .apcount{color:var(--accent)}
 .apsearch{position:relative;flex:1 1 auto;min-width:0}
 .apfilter{width:100%;height:38px;font-size:13px;color:var(--text);
   background:var(--w6);border:1px solid var(--w14);border-radius:10px;
   padding:0 32px 0 10px;font-family:inherit;box-sizing:border-box}
 .apfilter:focus{outline:none;border-color:var(--a64);background:var(--w8)}
 .apfilter::placeholder{color:var(--muted2)}
 .apclear{position:absolute;right:4px;top:50%;transform:translateY(-50%);
   width:30px;height:30px;border:0;border-radius:8px;background:transparent;
   color:var(--muted2);font-size:16px;line-height:1;display:flex;
   align-items:center;justify-content:center;padding:0}
 .apclear:active{background:var(--w10)}
 .apclear[hidden]{display:none !important}
 .apsrcwrap{position:relative}
 .apsrc{height:190px;overflow-y:auto;scrollbar-width:none;
   border:1px solid var(--w14);border-radius:10px;background:var(--w6);
   padding:3px;-webkit-overflow-scrolling:touch;box-sizing:border-box}
 .apsrc::-webkit-scrollbar{width:0;height:0}
 .apfade{position:absolute;left:1px;right:1px;bottom:1px;height:22px;
   border-radius:0 0 9px 9px;pointer-events:none;opacity:0;
   background:linear-gradient(to bottom,transparent,var(--panel,var(--surface)));
   transition:opacity .12s ease}
 .apsrcwrap.can-scroll:not(.at-end) .apfade{opacity:1}
 .apitem{width:100%;display:grid;grid-template-columns:minmax(0,1fr) auto;
   grid-template-areas:"nm tag" "pt sel";align-items:center;column-gap:7px;
   border:0;border-radius:8px;background:transparent;color:var(--text-dim);
   padding:6px 8px;text-align:left;font-family:inherit;min-height:44px;
   box-sizing:border-box}
 .apitem + .apitem{margin-top:2px}
 .apitem:active{background:var(--w10)}
 .apitem.on{background:var(--a26);box-shadow:inset 0 0 0 1px var(--a64)}
 .apitem .nm{grid-area:nm;font-size:13px;font-weight:600;color:var(--text);
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .apitem .tag{grid-area:tag;font-size:9.5px;color:var(--muted2);
   background:var(--w6);border:1px solid var(--w14);border-radius:5px;
   padding:0 5px;max-width:92px;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap;line-height:1.5}
 .apitem .pt{grid-area:pt;font-size:10.5px;color:var(--muted2);
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .apitem .sel{grid-area:sel;font-size:10px;font-weight:600;
   color:var(--accent);white-space:nowrap;display:none}
 .apitem.on .sel{display:block}
 .apitem.on .tag{border-color:var(--a64);color:var(--accent);
   background:transparent}
 .apsrcempty{padding:16px 8px;font-size:12.5px;color:var(--muted2);
   text-align:center}
 .appicked{min-height:16px;font-size:11px;line-height:16px;color:var(--muted2);
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .appicked.on{color:var(--accent)}
 .apgrid{display:grid;grid-template-columns:minmax(0,1.1fr) minmax(0,1fr);
   gap:7px}
 .apfield{display:flex;flex-direction:column;gap:3px;font-size:11px;
   color:var(--muted2);min-width:0}
 .aplabel{display:flex;align-items:center;gap:4px;font-size:11px;
   color:var(--muted2);white-space:nowrap}
 .aplabel i{font-style:normal;color:var(--warn)}
 .aplabel em{font-style:normal;color:var(--faint);font-size:10px}
 .apfield input{width:100%;height:40px;font-size:14px;color:var(--text);
   background:var(--w6);border:1px solid var(--w14);border-radius:10px;
   padding:0 10px;font-family:inherit;box-sizing:border-box}
 .apfield input:focus{outline:none;border-color:var(--a64);background:var(--w8)}
 .apfield input::placeholder{color:var(--faint)}
 .aperr{font-size:11px;line-height:15px;color:var(--warn)}
 .aperr[hidden]{display:none !important}
 .apnote{font-size:11.5px;line-height:1.45;color:var(--muted2);
   word-break:break-word}
 .apnote.bad{color:var(--warn)}
 .apnote[hidden]{display:none !important}
 .apctext{font-size:13.5px;line-height:1.65;color:var(--text-dim);
   word-break:break-word}
 .apfoot{flex:0 0 auto;display:flex;align-items:center;gap:8px;padding-top:2px}
 .apfoot .spacer{flex:1 1 auto}
 .apfoot .btn{min-height:42px;padding:8px 14px}
 .apfoot .btn.primary:disabled{background:var(--w8);color:var(--faint);
   border-color:transparent}
 /* 新建任务：全屏底部面板（只对 DSH 有目录时出现）。表面用 --panel 实色：
    美术主题的 card.bg 是半透明，直接当底会透出底下的列表。 */
 #sessNew{flex:0 0 auto;min-height:44px;padding:0 6px;border:0;
   background:transparent;color:var(--accent);font-size:12.5px;font-weight:700}
 #sessNew[hidden]{display:none !important}
 .sheet{position:fixed;inset:0;z-index:2147482999;
   background:var(--panel,var(--surface));display:flex;flex-direction:column;
   overscroll-behavior:contain}
 .sheet[hidden]{display:none !important}
 .shbar{flex:0 0 auto;display:flex;align-items:center;gap:8px;
   padding:calc(env(safe-area-inset-top,0px) + 10px) 14px 8px;
   border-bottom:1px solid var(--w14)}
 .shbar b{flex:1;font-size:15px;color:var(--text);font-weight:700;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .shx{flex:0 0 auto;min-height:36px;padding:4px 10px;border:1px solid var(--w18);
   border-radius:9px;background:var(--w6);color:var(--text-dim);
   font-family:inherit;font-size:13px}
 .shx[hidden]{display:none !important}
 .shbody{flex:1 1 auto;min-height:0;overflow-y:auto;scrollbar-width:none;
   padding-bottom:12px}
 .shbody::-webkit-scrollbar{width:0;height:0}
 .shfoot{flex:0 0 auto;display:flex;gap:10px;align-items:center;
   padding:10px 14px calc(10px + env(safe-area-inset-bottom));
   border-top:1px solid var(--w14)}
 .shnote{padding:8px 14px 0;font-size:11px;line-height:1.6;color:var(--muted2)}
 .shrow{display:flex;align-items:center;gap:10px;width:100%;min-height:46px;
   padding:11px 14px;background:none;border:0;border-bottom:1px solid var(--w6);
   font-family:inherit;font-size:14px;color:var(--text);text-align:left}
 .shrow:last-child{border-bottom:none}
 .shrow .k{flex:0 0 auto;font-size:12.5px;color:var(--muted2);min-width:64px}
 .shrow .v{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;
   white-space:nowrap}
 .shrow .v.dim{color:var(--muted2)}
 .shrow .fwd{flex:0 0 auto;color:var(--muted)}
 .shrow .chk{flex:0 0 auto;color:var(--accent);font-weight:700}
 .shrow .stt{flex:0 0 auto;font-size:11px;border-radius:7px;padding:2px 7px;
   background:var(--w8);color:var(--muted2)}
 .shrow .stt.on{color:var(--ok)}
 .shrow .stt.bad{color:var(--warn)}
 .shrow .sub{font-size:11px;color:var(--muted2);margin-top:2px;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
  /* 已有工作区：整行一步选中，右侧「浏览 ›」才进目录页挑子目录。 */
  .ntwsrow{padding:0 4px 0 0;gap:2px}
  .ntwsrow.on{background:var(--a26)}
  .ntwspick{flex:1;min-width:0;display:flex;align-items:center;gap:10px;
    min-height:46px;padding:11px 6px 11px 14px;border:0;background:none;
    font-family:inherit;font-size:14px;color:var(--text);text-align:left}
  .ntwspick:active{background:var(--w6)}
  .ntwsrow.on .ntwspick .v{color:var(--accent);font-weight:600}
  .ntwsrow.on .ntwspick .fwd{color:var(--accent)}
  .ntwsgo{flex:0 0 auto;min-height:44px;padding:0 4px 0 8px;border:0;
    background:transparent;color:var(--muted2);
    font-family:inherit;font-size:11.5px;white-space:nowrap}
  .ntwsgo:active{color:var(--accent)}
 .shtext{margin:10px 14px 0;padding:10px 12px;min-height:78px;max-height:170px;
   width:calc(100% - 28px);box-sizing:border-box;border-radius:12px;
   border:1px solid var(--w14);background:var(--w6);color:var(--text);
   font-family:inherit;font-size:15px;line-height:1.5;resize:none;outline:none}
 .shtext:focus{border-color:var(--a64)}
 .shchips{display:flex;flex-wrap:wrap;gap:6px;padding:10px 14px 0}
 .shchip{min-height:34px;padding:4px 11px;border-radius:10px;
   border:1px solid var(--w14);background:var(--w6);color:var(--text-dim);
   font-family:inherit;font-size:12.5px}
 .shchip.on{border-color:var(--a64);background:var(--a26);color:var(--accent);
   font-weight:600}
 .ntcrumbs{display:flex;align-items:center;gap:2px;padding:10px 10px 0;
   overflow-x:auto;white-space:nowrap;scrollbar-width:none}
 .ntcrumbs::-webkit-scrollbar{width:0;height:0}
 .ntcrumb{border:0;background:none;color:var(--muted2);font-family:inherit;
   font-size:12.5px;padding:5px 6px;border-radius:7px;flex:0 0 auto;max-width:190px;
   overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .ntcrumb.here{color:var(--text);font-weight:700}
 .ntcrumb:disabled{opacity:1}
 .ntsep{color:var(--muted);font-size:11px;flex:0 0 auto}
 .shbtn{flex:1;min-height:44px;border-radius:11px;border:1px solid var(--w18);
   background:var(--w6);color:var(--text-dim);font-family:inherit;font-size:14px}
 .shbtn.primary{background:var(--accent);border-color:transparent;
   color:var(--on-accent);font-weight:700}
 .shbtn:disabled{opacity:.5}
 /* 底部主导航：干净底栏，仅选中项亮起实底胶囊（图标+文字），未选中保持轻量。 */
 #tabbar{flex:0 0 auto;display:flex;align-items:center;gap:6px;
   border-top:1px solid var(--w14);
   background:var(--surface);
   padding:6px 10px calc(6px + env(safe-area-inset-bottom,0px))}
 #tabbar .tab{flex:1 1 0;min-width:0;min-height:50px;border-radius:12px;
   border:1px solid transparent;background:transparent;color:var(--text-dim);
   font-family:inherit;font-size:11px;font-weight:500;padding:4px 6px;
   display:flex;flex-direction:column;align-items:center;justify-content:center;
   gap:3px;position:relative}
 #tabbar .tab svg{width:23px;height:23px;display:block;pointer-events:none}
 #tabbar .tab .tlab{display:block;line-height:1.2;pointer-events:none}
 #tabbar .tab.active{color:var(--accent);border-color:transparent;
   background:transparent;font-weight:600}
 #tabbar .tab:active{background:var(--w8)}
 #tabbar .tab.active:active{background:var(--a36)}
 #tabbar .tab .count{position:absolute;top:4px;left:calc(50% + 5px);
   font-size:9.5px;font-weight:700;line-height:1;color:#ffffff;
   background:var(--danger);border-radius:9px;padding:3px 4px;min-width:16px;
   text-align:center;pointer-events:none;box-shadow:0 0 0 1.5px var(--surface)}
 /* 待我处理筛选/排序：同一高度（38px）、同一圆角（12px）与同一淡灰底，
    左右像一套工具条；分段内部按钮 32px + 伪元素扩到 ≥44px 触控面积。 */
 #workBar{flex:0 0 auto;display:flex;align-items:center;gap:8px;
   padding:2px 14px 4px}
 #stageRow{flex:1 1 auto;min-width:0;display:flex;align-items:center;gap:2px;
   padding:3px;border-radius:12px;background:var(--w8);
   border:1px solid transparent}
 .wstage{flex:1 1 0;min-width:0;display:inline-flex;align-items:center;justify-content:center;
   gap:3px;min-height:32px;padding:0 4px;border-radius:9px;white-space:nowrap;
   border:1px solid transparent;background:transparent;color:var(--muted);
   font-family:inherit;font-size:12px;font-weight:600;position:relative}
 .wstage::after{content:'';position:absolute;inset:-6px -1px}
 .wstage .wn{font-size:10.5px;color:var(--muted2);opacity:.78;font-variant-numeric:tabular-nums;
   font-weight:500}
 .wstage.on{background:var(--surface);border-color:transparent;color:var(--accent);
   box-shadow:0 1px 3px var(--w8)}
 .wstage.on .wn{color:var(--accent);opacity:1}
 #emptyReset{margin:4px auto 0;display:block;min-width:140px}
 #emptyReset[hidden]{display:none !important}

 .msel{position:relative;display:inline-flex;align-items:center;min-width:0;flex:0 0 auto}
 select.msel-native{position:absolute!important;left:0!important;top:0!important;
   width:1px!important;height:1px!important;min-height:0!important;padding:0!important;
   margin:0!important;border:0!important;opacity:0!important;pointer-events:none!important;
   clip-path:inset(50%);overflow:hidden}
 .msel-txt{flex:1 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;text-align:left}
 .msel-chev{flex:0 0 12px;width:12px;height:12px;color:var(--muted);display:inline-flex;
   align-items:center;justify-content:center;transition:transform .16s ease,color .12s}
 .msel-chev svg{width:12px;height:12px;display:block}
)HTML") + QString::fromUtf8(R"HTML( .msel.open .msel-chev{transform:rotate(180deg);color:var(--accent)}
 .msel-menu[hidden]{display:none !important}
 .msel-menu::-webkit-scrollbar{width:0;height:0;display:none}
 @keyframes mselIn{from{opacity:0;transform:translateY(-4px) scale(.98)}to{opacity:1;transform:none}}
)HTML") + QString::fromUtf8(R"HTML( @keyframes mselInUp{from{opacity:0;transform:translateY(4px) scale(.98)}to{opacity:1;transform:none}}
 @media (prefers-reduced-motion:reduce){.msel-menu{animation:none}}
 .msel-item:disabled{opacity:.42;pointer-events:none}
 .msel-item .itxt{flex:1 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
 .msel-item.sel .ick{opacity:1}

 .msel[data-for="workSort"]{flex:0 0 auto;width:92px;height:38px;min-height:38px}
 .msel-btn{appearance:none;-webkit-appearance:none;font-family:inherit;
   font-size:12px;font-weight:600;color:var(--text-dim);background-color:var(--w8);
   border:1px solid transparent;border-radius:12px;padding:0 8px 0 11px;
   height:38px;min-height:38px;width:100%;box-sizing:border-box;
   display:inline-flex;align-items:center;justify-content:space-between;gap:4px;
   outline:none;-webkit-tap-highlight-color:transparent}
 .msel-btn:active{background-color:var(--w10)}
 .msel-btn:focus-visible{box-shadow:0 0 0 3px var(--a26)}
 .msel.open>.msel-btn{background-color:var(--w10);border-color:var(--a64);color:var(--text)}
 .msel-menu{position:fixed;z-index:2147483000;box-sizing:border-box;width:auto;
   min-width:160px;max-width:min(300px,calc(100vw - 24px));
   max-height:min(340px,calc(100vh - 120px));overflow-y:auto;scrollbar-width:none;
   padding:6px;border-radius:14px;border:1px solid var(--w18);
   background:var(--panel,var(--surface,#fff));
   box-shadow:0 14px 36px rgba(0,0,0,.22),0 2px 8px rgba(0,0,0,.10);
   overscroll-behavior:contain;animation:mselIn .14s ease-out;transform-origin:top left}
 .msel-menu.msel-up{animation-name:mselInUp;transform-origin:bottom left}
 .msel-item{display:flex;align-items:center;gap:10px;width:100%;box-sizing:border-box;
   min-height:44px;padding:6px 12px;border:0;border-radius:10px;background:transparent;
   color:var(--text);font-family:inherit;font-size:14px;line-height:1.3;
   text-align:left;cursor:pointer;outline:none;-webkit-tap-highlight-color:transparent}
 .msel-item:active{background:var(--w10)}
 .msel-item:focus{background:var(--w10)}
 .msel-item.sel{background:var(--option-hi,var(--a26));color:var(--text);font-weight:600}
 .msel-item .ick{flex:0 0 16px;width:16px;height:16px;display:inline-flex;align-items:center;
   justify-content:center;color:var(--accent);opacity:0}
 .msel-item .ick svg{width:16px;height:16px;display:block}
</style>
<script>
/* 首帧主题：applyTheme 每次把当前 CSS 变量快照存进 localStorage；退出重进
   （WebView 重新载入）时，在 /m/state 回来之前先套上这份快照，别先闪一帧浅色底。
   （2027-01-01 用户：局域网深浅色退出重进先闪一下浅色） */
(function(){
 try{
  var raw=localStorage.getItem('armc_theme_boot');if(!raw)return;
  var c=JSON.parse(raw),r=document.documentElement.style,o=c.tokens||{};
  for(var k in o){if(Object.prototype.hasOwnProperty.call(o,k))r.setProperty(k,o[k]);}
  if(c.panel)r.setProperty('--panel',c.panel);
  if(c.hi)r.setProperty('--option-hi',c.hi);
  if(c.colorScheme)r.setProperty('color-scheme',c.colorScheme);
  if(c.bg)r.backgroundColor=c.bg;
  if(c.image){
   var st=document.createElement('style');
   st.textContent='body{background-image:linear-gradient('+c.veil+','+c.veil+'),url("'+c.image+'");background-size:cover,cover;background-position:center,center}';
   document.head.appendChild(st);
  }
 }catch(e){}
})();
</script>
</head><body>
<div id="pair" hidden>
 <div class="pbox">
  <div class="plogo">A</div>
  <h2>配对这台手机</h2>
  <p>在电脑上打开 AgentRMC → 系统 → 手机访问，扫二维码；扫不了就输入 6 个配对词（空格隔开，连着打也行）。10 分钟内有效。</p>
  <input id="pairName" placeholder="设备名字" maxlength="40">
  <input id="pairCode" placeholder="6 个配对词" autocomplete="off" autocapitalize="off" autocorrect="off" spellcheck="false">
  <button id="pairBtn" class="btn primary">配对</button>
  <div id="pairErr"></div>
 <div id="pairTech"></div>
 </div>
</div>
<div id="app" hidden>
 <div id="offline" hidden>连接不上电脑，正在重试…</div>
 <div id="pages">
  <div id="pwork" class="page">
   <div id="workBar">
)HTML") + QString::fromUtf8(R"HTML(    <div id="stageRow" role="group" aria-label="按阶段筛选"></div>
    <select id="workSort" aria-label="待办排序方式" title="待办排序方式">
     <option value="priority">优先级</option>
     <option value="updated">最近活跃</option>
     <option value="waiting">等待最久</option>
    </select>
   </div>
   <div id="workHint">
    <span id="workHintText">左滑标为已处理 · 右滑回 Agent · 长按多选</span>
    <button id="multiSw" aria-pressed="false">多选</button>
    <button class="tsw" id="themeBtn" type="button" aria-label="切换深浅色" title="切换深浅色"></button>
   </div>
   <div id="list" class="scroll"></div>
   <div id="batchBar" hidden>
    <span id="batchCount">已选 0</span>
    <button class="hbtn" id="batchAll">全选</button>
    <button class="btn primary" id="batchAck">✓ 标为已处理</button>
    <button class="btn" id="batchCancel">取消</button>
   </div>
   <div id="empty" class="empty" hidden>
    <h3>没有需要你处理的事</h3>
    <p>Agent 等你确认、或任务做完时，这里会自动出现一条。<br>喊你靠电脑桌宠的语音；这一页开着时自动刷新。</p>
    <button class="btn" type="button" id="emptyReset" hidden>查看全部待办</button>
   </div>
  </div>
  <div id="pdispatch" class="page" hidden>
   <div class="dispatchhead">
    <div class="dheadtext">
     <h2 class="dtitle">选会话派任务</h2>
     <p class="dsub" id="dispatchCount">先看上下文，再决定派给谁</p>
    </div>
    <button id="sessNew" hidden>＋ 新建任务</button>
    <button id="agentEditBtn" type="button" hidden aria-pressed="false">编辑</button>
    <button id="sessRefresh">刷新</button>
   </div>
   <div id="agentChips"></div>
   <div id="sessList" class="scroll"></div>
   <div id="sessEmpty" class="dempty" hidden>
    <h3>还没有可读的会话</h3>
    <p>电脑上的 Agent 产生过会话后，这里会按项目列出来。<br>只读本地会话库，不会改动 PC 当前会话。</p>
   </div>
  </div>
  <div id="papps" class="page" hidden>
   <div class="apbar">
    <div class="apgroup">
     <button class="hbtn apedit" id="appsEdit" aria-pressed="false" aria-label="编辑应用" title="编辑应用：进入后可移除自定义应用或隐藏内置应用"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="round" stroke-linejoin="round"><path d="M11 4H6.5A2.5 2.5 0 0 0 4 6.5v11A2.5 2.5 0 0 0 6.5 20h11a2.5 2.5 0 0 0 2.5-2.5V13"/><path d="M17.8 3.2a2.12 2.12 0 0 1 3 3L11 16l-4 1 1-4 9.8-9.8Z"/></svg></button>
     <button class="hbtn" id="appsRestore" hidden aria-label="恢复默认" title="恢复默认：显示被隐藏的内置应用"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M3.5 12a8.5 8.5 0 1 0 2.5-6L3 9"/><path d="M3 3v6h6"/></svg></button>
     <button class="hbtn" id="appsRescan" aria-label="重新扫描" title="重新扫描开始菜单"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M20.5 12a8.5 8.5 0 1 1-2.5-6L21 9"/><path d="M21 3v6h-6"/></svg></button>
     <button class="hbtn apadd" id="appsAdd" aria-label="添加应用" title="添加应用：从开始菜单 / 桌面直接挑，或手填名字和 exe/快捷方式/网址路径"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round"><path d="M12 5v14M5 12h14"/></svg></button>
    </div>
   </div>
   <div id="appsBody" class="scroll"></div>
   <div class="apmask" id="apMask" hidden>
    <div class="apbox" role="dialog" aria-modal="true" aria-labelledby="apTitle">
     <div class="aphead"><b id="apTitle">添加应用</b><button class="apx" id="apClose" aria-label="关闭">×</button></div>
     <div id="apForm" class="apbody">
      <div class="apsrcbar">
       <div class="aptabs">
        <button type="button" class="aptab on" data-src="startmenu">开始菜单<span class="apcount" id="apCountStart"></span></button>
        <button type="button" class="aptab" data-src="desktop">桌面<span class="apcount" id="apCountDesk"></span></button>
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
       <input id="apPath" placeholder="C:\Program Files\...\app.exe" autocomplete="off" spellcheck="false">
       <span class="aperr" id="apPathErr" hidden></span>
      </div>
      <div class="apnote" id="apNote" hidden></div>
     </div>
     <div id="apConfirm" class="apbody" hidden>
      <div class="apctext" id="apCText"></div>
      <div class="apnote" id="apCNote" hidden></div>
     </div>
     <div class="apfoot">
      <button class="btn" id="apCancel">取消</button>
      <span class="spacer"></span>
      <button class="btn primary" id="apConfirmBtn" hidden>确认</button>
      <button class="btn primary" id="apSave" disabled>保存</button>
     </div>
    </div>
   </div>
  </div>
  <div id="pchat" class="page" hidden>
   <div class="chathead">
    <button class="cicobtn" id="chatBack" aria-label="返回待办"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M15 5 8 12l7 7"/></svg></button>
    <div class="chtitles"><div class="name" id="chatTitle"></div><div class="where" id="chatSub"></div></div>
    <button class="cicobtn" id="chatRefresh" title="刷新记录" aria-label="刷新记录"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M20.5 12a8.5 8.5 0 1 1-2.5-6L21 9"/><path d="M21 3v6h-6"/></svg></button>
    <button class="cicobtn" id="chatFiles" title="产物与文件" aria-label="产物与文件"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M3 7.5A2 2 0 0 1 5 5.5h4l2 2.5h8a2 2 0 0 1 2 2v7.5a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2Z"/></svg></button>
   </div>
   <div class="chatwrap">
    <div class="chatlist" id="chatList"></div>
    <button class="newpill" id="chatNew" hidden>有新消息 ↓</button>
   </div>
   <div class="chatfoot">
    <div class="cbar" id="chatBar" hidden>
      <div class="cnotice" id="chatNotice"></div>
    </div>
    <div class="cbox">
     <input id="chatFile" type="file" multiple hidden>
     <div class="catts" id="chatAtts" hidden></div>
     <div class="cup" id="chatUp" hidden>
      <div class="cupbar"><i id="chatUpFill"></i></div>
      <span id="chatUpLabel"></span>
     </div>
     <div class="ctools" id="chatTools" hidden>
      <button class="ctool" id="chatPermChip" hidden aria-haspopup="listbox"><span>权限</span><b id="chatPermName">…</b><span class="caret">▾</span></button>
      <button class="ctool" id="chatCmdBtn" aria-label="打开命令与技能菜单"><b>/</b><span>命令与技能</span></button>
      <button class="ctool" id="chatAtBtn" aria-label="插入文件或会话引用"><b>@</b><span>文件 / 会话</span></button>
     </div>
     <textarea id="chatText" rows="1" placeholder="写一句任务，派到这个会话…" enterkeyhint="send"></textarea>
     <div class="crow">
      <button class="modelchip" id="chatModelChip" hidden><b id="chatModelLabel">选择模型</b><span class="lvl" id="chatModelLvl" hidden></span><span class="caret"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"><path d="m6 9 6 6 6-6"/></svg></span></button>
      <button class="cicobtn" id="chatAttach" title="传文件" aria-label="传文件"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M20.4 11.6 12 20a5 5 0 0 1-7-7l8.5-8.5a3.4 3.4 0 0 1 4.8 4.8L9.7 17.9a1.8 1.8 0 0 1-2.5-2.5l7.8-7.8"/></svg></button>
      <span class="cchars" id="chatChars" hidden></span>
      <button class="csend" id="chatSend" data-label="派发" aria-label="派发" title="派发"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 12l16-7-6.3 16-2.9-6.4L4 12Z"/></svg></button>
      </div>
     </div>
    <div class="mpanel" id="chatModelPanel" hidden>
     <button class="mpback" id="chatMpBack">‹ 上一步</button>
     <div class="mplist" id="chatMpList"></div>
     <div class="mpthought" id="chatMpThought" hidden>
      <div class="trow"><span class="tkey">思考强度</span><b id="chatMpTVal">默认</b></div>
      <div class="mpchips" id="chatMpChips"></div>
     </div>
     <button class="mpcommit" id="chatMpCommit" hidden>设为当前模型</button>
     <div class="mpfoot" id="chatMpFoot">管理模型</div>
    </div>
    <div class="mpanel" id="chatFilePanel" hidden>
     <div class="fphead"><b>产物与文件</b><span id="chatFileCount"></span><button class="fpx" id="chatFileClose" aria-label="关闭">×</button></div>
     <div class="mplist" id="chatFileList"></div>
     <div class="mpfoot">点文件名下载到手机</div>
    </div>
    <div class="mpanel" id="chatSlashPanel" hidden>
     <div class="fphead"><b>命令与技能</b><span id="chatSlashHint"></span><button class="fpx" id="chatSlashClose" aria-label="关闭">×</button></div>
     <div class="mplist" id="chatSlashList"></div>
    </div>
    <div class="mpanel" id="chatAtPanel" hidden>
     <div class="fphead"><b>引用上下文</b><span id="chatAtHint"></span><button class="fpx" id="chatAtClose" aria-label="关闭">×</button></div>
     <div class="mplist" id="chatAtList"></div>
    </div>
    <div class="mpanel" id="chatPermPanel" hidden>
     <div class="fphead"><b>权限档位</b><span></span><button class="fpx" id="chatPermClose" aria-label="关闭">×</button></div>
     <div class="mplist" id="chatPermList"></div>
     <div class="mpfoot">对这条会话生效</div>
    </div>
   </div>
  </div>
 </div>
 <nav id="tabbar" aria-label="主导航">
  <button type="button" class="tab active" data-tab="0" aria-current="page"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M9 11l3 3L22 4"/><path d="M21 12v7a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h11"/></svg><span class="tlab">待我处理</span><span class="count" id="tabCount" hidden></span></button>
  <button type="button" class="tab" data-tab="1"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M22 2L11 13"/><path d="M22 2l-7 20-4-9-9-4 20-7z"/></svg><span class="tlab">派发</span></button>
  <button type="button" class="tab" data-tab="2"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><rect x="3" y="3" width="7" height="7" rx="1.5"/><rect x="14" y="3" width="7" height="7" rx="1.5"/><rect x="3" y="14" width="7" height="7" rx="1.5"/><rect x="14" y="14" width="7" height="7" rx="1.5"/></svg><span class="tlab">应用</span></button>
 </nav>
</div>
<div class="sheet" id="ntSheet" hidden>
 <div class="shbar">
  <button class="shx" id="ntBack" hidden>‹ 上一步</button>
  <b id="ntTitle">新建任务</b>
  <button class="shx" id="ntClose" aria-label="关闭">关闭</button>
 </div>
 <div class="shbody" id="ntBody"></div>
 <div class="shfoot" id="ntFoot" hidden></div>
</div>
<div class="imgview" id="imgView" hidden>
 <div class="ivbar">
  <span class="ivname" id="ivName"></span>
  <button class="ivbtn" id="ivSave">保存到手机</button>
  <button class="ivbtn" id="ivClose" aria-label="关闭">关闭</button>
 </div>
 <div class="ivstage" id="ivStage"></div>
</div>
<div id="dlHud" hidden>
 <div class="dlrow">
  <span class="dlname" id="dlName"></span>
  <span class="dlstat" id="dlStat"></span>
  <button type="button" class="dlx" id="dlCancel" aria-label="取消下载">取消</button>
 </div>
 <progress id="dlBar" max="100" aria-labelledby="dlName"></progress>
</div>
<div id="dlSay" class="sr" role="status"></div>
<div id="toast"></div>
<div id="agUndoBar" hidden role="status"><span id="agUndoTxt"></span><button type="button" id="agUndoBtn">撤销</button><button type="button" id="agUndoClose" aria-label="关闭">×</button></div>
<script>
)HTML") + QString::fromUtf8(R"HTML(let STATE=null,tab=0,timer=null,lastSig='',appsSig='',APPS_EDITING=false;
const AP_ICON_EDIT='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="round" stroke-linejoin="round"><path d="M11 4H6.5A2.5 2.5 0 0 0 4 6.5v11A2.5 2.5 0 0 0 6.5 20h11a2.5 2.5 0 0 0 2.5-2.5V13"/><path d="M17.8 3.2a2.12 2.12 0 0 1 3 3L11 16l-4 1 1-4 9.8-9.8Z"/></svg>';
const AP_ICON_DONE='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"><path d="M4.5 12.5l5 5L19.5 6.5"/></svg>';
// 会话工作目录：待办本身可能没有 project（无工作区任务），这时用 transcript
// 带回的 cwd 兜底——产物面板、上传、下载全靠它（2026-11-20 用户报：无工作区
// 任务里 agent 生成的主题文件在 RMC 里下载不了）。
function chatProjectPath(){
 return String(chatProject||(chatMeta&&chatMeta.project)||'');
}
let chatId='',chatMsgs=[],chatIds=new Set(),chatTotal=0,chatHasMore=false,chatLoading=false,chatAtBottom=true,chatMeta={},chatModel='',chatLive=null;
let chatKind='work',chatExe='',chatSession='',chatProject='',chatAgentName='',chatCanDispatch=true;
// 输入框草稿（文本 + 已传附件）：按会话存 localStorage，退出会话/退出页面再回来
// 不丢，成功发出后才清。附件在电脑上已落盘，草稿只记元数据（图片预览走 /m/file）。
const CHAT_DRAFT_STORE=String.fromCharCode(97,114,109,99,95,99,104,97,116,95,100,114,97,102,116,115,95,118,49);
let chatDraftKey='',DRAFT_SUSPEND=0,draftPersistTimer=0,CHAT_DRAFTS={};
try{const raw=localStorage.getItem(CHAT_DRAFT_STORE);if(raw){
 const parsed=JSON.parse(raw);if(parsed&&typeof parsed==='object'&&!Array.isArray(parsed))CHAT_DRAFTS=parsed;
}}catch(_){}
let CATALOG=null,catalogLoading=false,catalogAt=0,catalogError='',dispatchSig='',selectedExe='';
let AGENT_EDIT=false,agUndoTimer=null,agUndoFn=null;const AGENT_PENDING=new Set();
const GROUP_STATE=new Map();  // 项目折叠态：跨轮询/切换 Agent/进出聊天保持
const $=id=>document.getElementById(id);
const COLOR={'needs-me':'var(--pending)','review':'var(--ok)','working':'var(--info)'};
const LABEL={'needs-me':'等你处理','review':'待验收','working':'进行中'};
// 颜色解析/合成：只认 #rgb(a) 与 rgb(a)()，主题 token 就这两种写法。
function rgbaOf(v){
 if(!v)return null;
 const s=String(v).trim();
 let m=/^#([0-9a-f]{3,8})$/i.exec(s);
 if(m){
  let h=m[1];
  if(h.length===3||h.length===4)h=h.split('').map(c=>c+c).join('');
  // 每个通道两位十六进制，下标是 i*2。以前写成 i（字符位置），#171d26 会被
  // 读成 23,113,29——dark 主题的上浮面板整块发绿就是这么来的（2026-12-13 做
  // 下载进度浮层时在 dark 截图里撞见）。桌面页 WorkWebView 有一份同名同错的。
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
// 半透明卡片色合成到不透明底：上浮面板（模型/电脑文件）必须实心，否则
// 透出底下聊天气泡就读不清了。底只用同色系 card.bg2 或按卡片亮度挑的中性色，
// 不能用主题 bg——插画主题的 bg 是插画主色，会把面板染成粉紫。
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
// 实色直接写进面板元素：走 CSS 变量万一没生效，面板退回半透明，而 WebView2
// 里半透明区域合成出来是洋红。
function setPanelSolid(panel){
 document.querySelectorAll('.mpanel').forEach(el=>{
  el.style.background=panel||'';
 });
}
const TOKENS={'--bg':'bg','--surface':'card.bg','--surface2':'card.bg2',
 '--text':'text','--text-soft':'text.soft','--text-dim':'text.dim',
 '--muted':'muted','--muted2':'muted.2','--ghost':'ghost','--faint':'faint',
 '--line':'line','--accent':'accent','--accent-hover':'accent.hover',
 '--on-accent':'on.accent','--danger':'danger','--warn':'warn','--ok':'ok',
 '--pending':'pending','--info':'info','--w6':'w6','--w8':'w8','--w10':'w10',
 '--w14':'w14','--w18':'w18','--w30':'w30','--a26':'a26','--a36':'a36','--a64':'a64'};
function applyTheme(t){
 const s=document.documentElement.style;
 Object.keys(TOKENS).forEach(v=>{if(t[TOKENS[v]]) s.setProperty(v,t[TOKENS[v]]);});
 // 上浮面板要实色底（主题 card.bg 可能是半透明，见 panelSolid 注释）。
 const panel=panelSolid(t);
 if(panel)s.setProperty('--panel',panel);
 setPanelSolid(panel);
 // 原生控件（select 展开层/滚动条/输入框）跟随主题明暗。
 const cardA=rgbaOf(t['card.bg']);
 document.body.classList.toggle('art',!!(cardA&&cardA[3]<0.98));
 const pcol=rgbaOf(panel||t['card.bg']||t.bg);
 if(pcol){
  const lum=pcol[0]*0.299+pcol[1]*0.587+pcol[2]*0.114;
  s.colorScheme=lum>140?'light':'dark';
 }
 // 下拉选中/悬停高亮：强调色合到实色面板上，得到实色高亮（对比度可控）。
 const hiSrc=rgbaOf(t.a36||t.a26||t.accent);
 if(pcol&&hiSrc){
  const hiA=Math.max(0.18,Math.min(0.42,hiSrc[3]||0.28));
  const mixCh=i=>Math.round(hiSrc[i]*hiA+pcol[i]*(1-hiA));
  s.setProperty('--option-hi','rgb('+mixCh(0)+','+mixCh(1)+','+mixCh(2)+')');
 }
 const b=document.body.style;
 b.backgroundColor=t.bg||'var(--bg)';
 if(t.image){
  // 桌面走 WebView2 虚拟域名；手机走要令牌的 /m/theme/ 真实路由（cookie 自动带）。
  const url=t.image.replace('https://agentrmc.theme/','/m/theme/');
  const veil=t.veil||'transparent';
  b.backgroundImage='linear-gradient('+veil+','+veil+'), url("'+url+'")';
  b.backgroundSize='cover, cover';b.backgroundPosition='center, center';
 }else{b.backgroundImage='none';}
 // 给重进页面的首帧脚本用：把刚算好的 CSS 变量快照缓存下来。
 try{
  const c={tokens:{},panel:panel||'',hi:s.getPropertyValue('--option-hi')||'',
   colorScheme:s.colorScheme||'',bg:t.bg||t.base||'',veil:t.veil||'transparent',
   image:t.image?t.image.replace('https://agentrmc.theme/','/m/theme/'):''};
  Object.keys(TOKENS).forEach(k=>{const v=s.getPropertyValue(k);if(v)c.tokens[k]=v;});
  localStorage.setItem('armc_theme_boot',JSON.stringify(c));
 }catch(e){}
 syncThemeBtn();
}
const THEME_SUN_SVG='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round"><circle cx="12" cy="12" r="4.2"/><path d="M12 2.5v2.2M12 19.3v2.2M4.9 4.9l1.6 1.6M17.5 17.5l1.6 1.6M2.5 12h2.2M19.3 12h2.2M4.9 19.1l1.6-1.6M17.5 6.5l1.6-1.6"/></svg>';
const THEME_MOON_SVG='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M20.5 14.2A8.5 8.5 0 0 1 9.8 3.5a8.5 8.5 0 1 0 10.7 10.7Z"/></svg>';
function themeIsLight(){return document.documentElement.style.colorScheme==='light';}
function syncThemeBtn(){
 const b=$('themeBtn');if(!b)return;
 const light=themeIsLight();
 b.innerHTML=light?THEME_MOON_SVG:THEME_SUN_SVG;
 b.title=light?'当前浅色 · 点按切换深色':'当前深色 · 点按切换浅色';
 b.setAttribute('aria-label',b.title);
}
$('themeBtn').onclick=async()=>{
 const b=$('themeBtn');if(b.disabled)return;
 const to=themeIsLight()?'dark':'light';
 b.disabled=true;
 const res=await postResult({cmd:'setScheme',scheme:to});
 b.disabled=false;
 if(!res.ok){toast('切换失败：'+((res.data&&res.data.error)||('HTTP '+res.status)),2600);return;}
 load();  // 立刻重取 /m/state：电脑端 color_scheme 换了，新 theme token 随状态回来
};
function autoName(){
 const u=navigator.userAgent;
 if(/Android/i.test(u)) return 'Android 手机';
 if(/iPhone|iPad/i.test(u)) return 'iPhone';
 return '手机';
}
// 这台浏览器自己的稳定标识：首次打开生成 UUID 并持久化到 localStorage，
// 同时落一个非敏感持久 cookie（armc_did）兜底 localStorage 被清的情况。
// 服务端只用它区分「同一台设备」——多台手机可能共用同一个出口 IP，不能按 IP 合并。
const DEVICE_ID_KEY='armc_did';
function ensureDeviceId(){
 let id='';
 try{id=localStorage.getItem(DEVICE_ID_KEY)||'';}catch(e){}
 if(!id){
  try{
   const m=document.cookie.match(/(?:^|;\s*)armc_did=([^;]+)/);
   if(m){try{id=decodeURIComponent(m[1]);}catch(e){id=m[1];}}
  }catch(e){}
 }
 if(!id){
  try{
   if(typeof crypto!=='undefined'&&typeof crypto.randomUUID==='function'){
    id=crypto.randomUUID();
   }else if(typeof crypto!=='undefined'&&typeof crypto.getRandomValues==='function'){
    const b=new Uint8Array(16);crypto.getRandomValues(b);
    b[6]=(b[6]&15)|64;b[8]=(b[8]&63)|128;
    const h=[];for(let i=0;i<16;i++)h.push((b[i]+256).toString(16).slice(1));
    id=h.slice(0,4).join('')+'-'+h.slice(4,6).join('')+'-'+h.slice(6,8).join('')+'-'+h.slice(8,10).join('')+'-'+h.slice(10).join('');
   }
  }catch(e){}
 }
 if(!id){id='dev-'+Date.now().toString(16)+'-'+Math.random().toString(16).slice(2)+Math.random().toString(16).slice(2);}
 try{localStorage.setItem(DEVICE_ID_KEY,id);}catch(e){}
 try{document.cookie='armc_did='+encodeURIComponent(id)+'; Path=/m; Max-Age=31536000; SameSite=Strict';}catch(e){}
 return id;
}
function setNet(ok){
 if($('netDot'))$('netDot').className='dot'+(ok?' on':' bad');  // 品牌行已去掉，兼容旧 DOM
 $('offline').hidden=ok||!STATE;
}
// 老内核兜底（2026-11-20 实测）：AbortSignal.timeout 是 Chrome 103+ 的 API，
// 荣耀/百度浏览器的内核报 Chrome 97 — 直接调用会抛 TypeError，被 load() 的
// catch 吞成「连不上电脑」，页面永远停在配对屏（配对请求其实早就 200 成功了）。
function timeoutSignal(ms){
 try{
  if(typeof AbortSignal!=='undefined'&&typeof AbortSignal.timeout==='function')
   return AbortSignal.timeout(ms);
 }catch(e){}
 const c=new AbortController();
 setTimeout(()=>{try{c.abort();}catch(e){}},ms);
 return c.signal;
}
function errText(e){return (e&&(e.name||'Error'))+': '+((e&&e.message)||String(e));}
// 技术细节：红字是给人看的行动建议，真原因（异常/地址）落在灰字里，截图就能定位。
function pairTech(text){
 const el=$('pairTech');if(!el)return;
 el.textContent=text||'';
}
function showPair(){
 $('app').hidden=true;$('pair').hidden=false;
 if(timer){clearInterval(timer);timer=null;}
}
let netFails=0;  // 连续失败计数：2.5s 轮询偶发抖一两次不值得亮掉线横幅
async function load(){
 try{
  const r=await fetch('/m/state',{cache:'no-store',
   signal:timeoutSignal(8000)});
  if(r.status===401){showPair();return;}
  if(!r.ok) throw new Error('http '+r.status);
  netFails=0;
  setNet(true);
  const s=await r.json();
  $('pair').hidden=true;$('app').hidden=false;
  adopt(s);
 }catch(e){
  // 抖动容忍：连挂 3 轮（约 8s）才判掉线亮横幅，期间保留旧画面不闪。
  netFails++;
  if(!STATE){showPair();
   $('pairErr').textContent='连不上电脑：确认手机和电脑在同一个 Wi-Fi、电脑端已开启「手机访问」、防火墙已放行。';
   pairTech(errText(e)+' · '+location.href);}
  else if(netFails>=3) setNet(false);
 }
}
function startPoll(){
 if(timer)clearInterval(timer);
 load();
 timer=setInterval(()=>{if(!document.hidden){load();
  if(chatId)fetchTranscript(0,'append');
  else if(tab===1&&!catalogLoading&&Date.now()-catalogAt>20000)loadSessions();}},2500);
}
document.addEventListener('visibilitychange',()=>{
 if(document.hidden){if(chatDraftKey)draftFlush();}
 else if(STATE){load();if(chatId)fetchTranscript(0,'append');}
});
window.addEventListener('pagehide',()=>{if(chatDraftKey)draftFlush();});
async function doPair(code){
 $('pairErr').textContent='';pairTech('');$('pairBtn').disabled=true;
 const name=($('pairName').value||'').trim()||autoName();
 const deviceId=ensureDeviceId();
 try{
  const r=await fetch('/m/pair',{method:'POST',
   headers:{'Content-Type':'application/json','X-Requested-With':'fetch'},
   body:JSON.stringify({code:(code||'').trim(),name,deviceId})});
  if(r.ok){
   // 这两步哪一步炸了都不该说「连不上电脑」——那会让人去查 Wi-Fi。
   try{history.replaceState(null,'',location.pathname);}catch(e){pairTech('replaceState: '+errText(e));}
   try{startPoll();}catch(e){
    $('pairErr').textContent='配对成功，但页面没能启动（看下面灰字）。';
    pairTech('startPoll: '+errText(e));return;}
  }
  else if(r.status===429){$('pairErr').textContent='尝试次数太多，请 15 分钟后再试。';}
  else if(r.status===403){$('pairErr').textContent='请求被电脑拒了（跨站校验）。刷新页面再试一次。';}
  else{$('pairErr').textContent='配对码不对或已过期：在电脑「系统 → 手机访问」重新生成。';}
 }catch(e){
  $('pairErr').textContent='连不上电脑：确认同一 Wi-Fi、电脑端已开启「手机访问」、防火墙已放行。';
  pairTech(errText(e)+' · '+location.href);
 }
 $('pairBtn').disabled=false;
}
$('pairBtn').onclick=()=>doPair($('pairCode').value);
$('pairCode').addEventListener('keydown',e=>{if(e.key==='Enter')doPair($('pairCode').value);});
function buzz(ms){try{if(navigator.vibrate)navigator.vibrate(ms);}catch(e){}}
let toastTimer=null;
function toast(msg,ms){
 const el=$('toast');if(!el)return;
 el.textContent=msg;el.classList.add('on');
 if(toastTimer)clearTimeout(toastTimer);
 toastTimer=setTimeout(()=>el.classList.remove('on'),ms||1700);
}
// 图片查看器的三个出口：关闭按钮 / 点背景 / 保存到手机。
// 保存走的还是 saveFile（HEAD 探活 → 服务端 disposition），
// 下载契约不变，只是触发点从气泡换到浮层。
function ivBind(){
 const v=$('imgView');if(!v)return;
 $('ivClose').onclick=closeImgView;
 $('ivSave').onclick=()=>{if(ivUrl)saveFile(ivUrl);};
 // 点背景关闭，点图本身不关（否则想看细节就被弹出了）。
 v.onclick=e=>{if(e.target===v||e.target.id==='ivStage')closeImgView();};
}
ivBind();
async function postResult(obj){
 try{
  const r=await fetch('/m/action',{method:'POST',
   headers:{'Content-Type':'application/json','X-Requested-With':'fetch'},
   body:JSON.stringify(obj)});
  if(r.status===401){showPair();return {ok:false,status:401,data:{}};}
  let data={};try{data=await r.json();}catch(e){}
  if(r.status>=500)setNet(false);
  return {ok:r.ok,status:r.status,data};
 }catch(e){setNet(false);return {ok:false,status:0,data:{}};}
}
async function post(obj){return (await postResult(obj)).ok;}
async function act(obj){await post(obj);load();}
function base(p){const t=(p||'').replace(/[\/\\]+$/,'');
 const i=Math.max(t.lastIndexOf('/'),t.lastIndexOf('\\'));return i<0?t:t.slice(i+1);}
function hasProject(p){
 const b=base(p);
 return !!b&&b!=='.'&&b!=='..';
}
function projectName(p){return hasProject(p)?base(p):'未分类任务';}
// 同一 basename 可能是两个不同路径（例如 githubrepos\tuwen-editor 与
// Desktop\tuwen-editor）：归档状态必须按完整路径分开，不能合组。
function projectKey(p){
 return String(p||'').trim().replace(/[\\/]+$/,'').replace(/\//g,'\\').toLowerCase();
}
function projectParentName(p){
 const t=String(p||'').trim().replace(/[\\/]+$/,'');
 const i=Math.max(t.lastIndexOf('/'),t.lastIndexOf('\\'));
 return i<0?'':base(t.slice(0,i));
}
function agoText(iso){
 const t=Date.parse(iso||'');if(isNaN(t))return '';
 const s=Math.max(0,(Date.now()-t)/1000);
 if(s<60)return '刚刚';
 if(s<3600)return Math.floor(s/60)+' 分钟前';
 if(s<86400)return Math.floor(s/3600)+' 小时前';
 if(s<86400*30)return Math.floor(s/86400)+' 天前';
 return new Date(t).toLocaleDateString();
}
function where(it){if(!it.session_id) return '未关联会话';
 const b=base(it.project);
 if(b!=='.'&&b!=='..'&&b) return b;
 if(it.session_title) return it.session_title;
 return '会话 '+String(it.session_id).slice(0,8);}
// 同宿主同项目重名时补会话身份：优先标题（截 12 字），没标题才退短 id。
let WHERE_HITS={};
function whereLabel(it){
 let w=where(it);
 if(!it.session_id||w.indexOf('会话 ')===0||w==='未关联会话') return w;
)HTML") + QString::fromUtf8(R"HTML( if((WHERE_HITS[(it.title||'')+'|'+w]||0)>1){
)HTML") + QString::fromUtf8(R"HTML(  if(it.session_title&&w!==it.session_title){
   const t=it.session_title;
   w+=' · '+(t.length>12?t.slice(0,12)+'…':t);
  }else{
   w+=' · '+String(it.session_id).slice(0,6);
  }
 }
 return w;
}
function hhmm(iso){const t=Date.parse(iso||'');if(isNaN(t)) return '';
 const d=new Date(t);
 return String(d.getHours()).padStart(2,'0')+':'+String(d.getMinutes()).padStart(2,'0');}
function waitText(it){if(!it.attention_since) return '';
 const secs=(Date.now()-Date.parse(it.attention_since))/1000;
 if(!(secs>=600)) return '';const m=secs/60;
 if(m<60) return ' · 等 '+Math.floor(m)+' 分';
 if(m<1440) return ' · 等 '+Math.floor(m/60)+' 小时';
 return ' · 等 '+Math.floor(m/1440)+' 天';}
function isStale(it){return it.stage==='working'&&it.updated_at&&
 (Date.now()-Date.parse(it.updated_at))>1800000;}
// 静默时长写进标签：与桌面端同款文案（「静默 32 分」比「状态待确认」有用）。
function staleText(it){
 const t=Date.parse(it.updated_at||'');
 if(isNaN(t)) return '状态待确认';
)HTML") + QString::fromUtf8(R"HTML( const m=Math.floor((Date.now()-t)/60000);
 if(m<60) return '静默 '+m+' 分';
 if(m<1440) return '静默 '+Math.floor(m/60)+' 小时';
 return '静默 '+Math.floor(m/1440)+' 天';
}
function stageColor(it){return isStale(it)?'var(--muted)':(COLOR[it.stage]||'var(--muted)');}
function stageLabel(it){return isStale(it)?staleText(it):(LABEL[it.stage]||'待办');}
function rank(s){return s==='needs-me'?0:s==='review'?1:s==='working'?2:3;}
let workStage='all',workSortMode='priority';
function openItems(){
 const items=((STATE||{}).work||{}).items||[];
 return items.filter(i=>!i.done);
}
function attMs(it){const t=Date.parse(it.attention_since||it.updated_at||0);return isNaN(t)?0:t;}
function updatedMs(it){const t=Date.parse(it.updated_at||it.created_at||0);return isNaN(t)?0:t;}
function sortWorkList(list,mode){
 return list.sort((a,b)=>{
  if(mode==='updated')return updatedMs(b)-updatedMs(a)||rank(a.stage)-rank(b.stage);
  if(mode==='waiting'){
   const ra=rank(a.stage)<=1?0:1,rb=rank(b.stage)<=1?0:1;
   if(ra!==rb)return ra-rb;
   if(ra===0){const wa=attMs(a),wb=attMs(b);if(wa!==wb)return wa-wb;}
   return updatedMs(b)-updatedMs(a);
  }
  if(rank(a.stage)!==rank(b.stage))return rank(a.stage)-rank(b.stage);
  if(rank(a.stage)<=1){const wa=attMs(a),wb=attMs(b);if(wa!==wb)return wa-wb;}
  return updatedMs(b)-updatedMs(a);
 });
}
// 当前筛选 + 排序后的可见待办：多选全选/批量销账只作用这份列表。
function sortedItems(){
 return sortWorkList(openItems().filter(i=>workStage==='all'||i.stage===workStage),workSortMode);
}
// 回复正文开头常带「Agent名：」前缀（stop 提醒拼的），卡片标题已经是它，
// 剥掉免得一张卡里同一名字出现两遍（用户 2026-11-16）。
function stripAgentPrefix(msg,title){
 const t=String(title||'');const s=String(msg||'');
 if(!t) return s;
 if(s.startsWith(t+'：')) return s.slice(t.length+1);
 if(s.startsWith(t+': ')) return s.slice(t.length+2);
 if(s.startsWith(t+':')) return s.slice(t.length+1);
 return s;
}
// 列表摘要只读纯文本：Agent 汇报常带 Markdown（## 标题、**加粗**、`路径`、- 列表），
// 直接塞进两行卡片会露出满屏符号、把换行压成「内容 - 原因」。逐行去标记再拼成一句话。
function plainPreview(text){
 let s=String(text||'');
 s=s.replace(/```[\s\S]*?```/g,(m)=>m.replace(/^```[^\n]*\n?|```$/g,''));
 const out=[];
 s.split(/\r?\n/).forEach(line=>{
  let t=line.trim();
  if(!t)return;
  const head=/^#{1,6}\s+/.test(t);
  t=t.replace(/^#{1,6}\s+/,'').replace(/^>\s?/,'').replace(/^([-*+]|\d+[.)])\s+/,'');
  if(t)out.push(head&&!/[：:。，,]$/.test(t)?t+'：':t);
 });
 s=out.join(' ');
 s=s.replace(/!\[[^\]]*\]\([^)]*\)/g,' ')
    .replace(/\[([^\]]*)\]\([^)]*\)/g,'$1')
    .replace(/\*\*([^*]+)\*\*/g,'$1').replace(/__([^_]+)__/g,'$1')
    .replace(/`([^`]*)`/g,'$1').replace(/~~([^~]+)~~/g,'$1')
    .replace(/(^|\s)\*([^*\s][^*]*)\*(?=\s|$|[，。、；：,.!?])/g,'$1$2');
 return s.replace(/\s+/g,' ').trim();
}
// QQ 消息列表右上角时间：今天 HH:mm、昨天「昨天」、一周内「星期X」、更早「M/d」。
function qqTime(iso){
 const t=Date.parse(iso||'');if(isNaN(t))return '';
 const d=new Date(t),now=new Date();
 const day0=x=>new Date(x.getFullYear(),x.getMonth(),x.getDate()).getTime();
 const diff=Math.round((day0(now)-day0(d))/86400000);
 if(diff<=0)return hhmm(iso);
 if(diff===1)return '昨天';
 if(diff<7)return '星期'+'日一二三四五六'[d.getDay()];
 return (d.getMonth()+1)+'/'+d.getDate();
}
// 头像配色与字标：常见宿主用固定辨识色（WorkBuddy 蓝 W、WorkBuddy AI 靛 AI、ZCode 深灰 Z…），
// 未认识的宿主按名字哈希挑一组渐变 + 首字，保证同名同色、不同名尽量不同色。
const AVA_PALETTE=[['#60a5fa','#2563eb'],['#34d399','#059669'],['#a78bfa','#7c3aed'],
 ['#f472b6','#db2777'],['#38bdf8','#0284c7'],['#fb923c','#ea580c'],['#2dd4bf','#0d9488'],['#f87171','#dc2626']];
function avatarSpec(it){
 const raw=String(it.agent_exe||it.title||'Agent');
 const s=raw.toLowerCase(),t=String(it.title||'Agent').trim();
 if(s.indexOf('workbuddy ai')>=0||s.indexOf('workbuddyai')>=0||s.indexOf('workbuddy_ai')>=0)return {c1:'#818cf8',c2:'#4f46e5',txt:'AI'};
 if(s.indexOf('workbuddy')>=0)return {c1:'#60a5fa',c2:'#2563eb',txt:'W'};
 if(s.indexOf('zcode')>=0)return {c1:'#3f4756',c2:'#1f242d',txt:'Z'};
 if(s.indexOf('qoder')>=0&&s.indexOf('cn')>=0)return {c1:'#34d399',c2:'#059669',txt:'QC'};
 if(s.indexOf('qoder')>=0)return {c1:'#a78bfa',c2:'#7c3aed',txt:'Q'};
 if(s.indexOf('deepseek')>=0||s.indexOf('harness')>=0)return {c1:'#60a5fa',c2:'#3b5bfd',txt:'DS'};
 if(s.indexOf('squilla')>=0)return {c1:'#fbbf24',c2:'#d97706',txt:'S'};
 let h=0;for(let i=0;i<raw.length;i++)h=(h*31+raw.charCodeAt(i))>>>0;
 const pair=AVA_PALETTE[h%AVA_PALETTE.length];
 const cjk=t.match(/[\u4e00-\u9fff]/);
 const words=t.split(/\s+/).filter(Boolean);
 const txt=cjk?cjk[0]:((words.length>=2?words[0][0]+words[1][0]:t.slice(0,1)).toUpperCase());
 return {c1:pair[0],c2:pair[1],txt:txt||'A'};
}
// 手势阈值：先锁方向再跟手；过阈值后加阻尼，松手文案明确告诉用户会执行什么。
const SWIPE_MIN=60,SWIPE_MAX=116;
let ACTIVE_CARD=null;
function swipeOffset(dx){
 const a=Math.abs(dx),v=a<=SWIPE_MIN?a:SWIPE_MIN+(a-SWIPE_MIN)*.34;
 return Math.sign(dx)*Math.min(SWIPE_MAX,v);
}
function shortTitle(it,max){
 const t=String((it&&it.title)||'');
 const n=max||8;
 return t.length>n?t.slice(0,n)+'…':t;
}
// 销账动画：卡面滑出去 + 行高收掉，动画跑完列表才真的少一行。
function collapse(el){
 if(!el||el.classList.contains('gone'))return;
 // 先把当前高度钉成 px 并强制一次布局，再挂 .gone 收到 0——否则起始值是 auto，
 // max-height 不可插值，会直接跳到 0（卡片「啪」一下消失，没有滑出感）。
 el.style.maxHeight=el.offsetHeight+'px';
 void el.offsetHeight;
 el.classList.add('gone');
 requestAnimationFrame(()=>{el.style.maxHeight='0px';el.style.marginBottom='0px';});
}
function card(it){
 const d=(STATE||{}).dispatch||{};
 const notice=(d.noticeId===it.id)?(d.notice||''):'';
 const zcodeNotice=!!(notice&&d.noticeExe==='ZCode.exe');
 const selected=MULTI.sel.has(it.id);
 const el=document.createElement('div');
 el.className='card'+(MULTI.on?' multi':'')+(selected?' sel':'');
 el.dataset.id=it.id;el.tabIndex=0;
 // 手势底层：右滑（卡面往右走）露左边「打开 Agent」，左滑露右边「标为已处理」。
 const hl=document.createElement('div');hl.className='hint l';
 const hli=document.createElement('span');hli.className='ic';hli.textContent='▶';
 const hlt=document.createElement('span');hlt.className='label';hlt.textContent='打开';
 hl.append(hli,hlt);
 const hr=document.createElement('div');hr.className='hint r';
 const hrt=document.createElement('span');hrt.className='label';hrt.textContent='已处理';
 const hri=document.createElement('span');hri.className='ic';hri.textContent='✓';
 hr.append(hrt,hri);
 // 行面：左头像 + 右两行（名称/阶段标签/时间 + 来源：摘要），像 QQ 会话列表。
 const face=document.createElement('div');face.className='face';
 const chk=document.createElement('div');chk.className='chk'+(selected?' on':'');
 chk.setAttribute('aria-hidden','true');
 const ava=document.createElement('div');ava.className='ava';
 const sp=avatarSpec(it);
 ava.style.background='linear-gradient(145deg,'+sp.c1+','+sp.c2+')';
 ava.style.fontSize=sp.txt.length>=2?'15px':'22px';
 ava.textContent=sp.txt;
 // 程序真实图标盖在字母兜底上层：加载成功自然遮住字母；404/加载失败移除自己露出字母。
 // 圆形裁剪由 CSS border-radius:50% + object-fit:cover 完成；右下角不挂阶段状态点。
 if(it.icon){
  const im=document.createElement('img');
  im.className='ava-ic';im.alt='';im.decoding='async';
  im.onerror=()=>{im.remove();};
  im.src=String(it.icon);
  ava.append(im);
 }
 const bodyEl=document.createElement('div');bodyEl.className='cbody';
 const l1=document.createElement('div');l1.className='l1';
 const name=document.createElement('span');name.className='name';name.textContent=it.title||'';
 const stage=document.createElement('span');stage.className='stage';
 stage.style.color=stageColor(it);stage.textContent=stageLabel(it);
 const time=document.createElement('span');time.className='time';
 time.textContent=qqTime(it.updated_at);
 time.title=String(it.updated_at||'');
 l1.append(name,stage,time);
 const sub=document.createElement('div');sub.className='sub';
 const msgTxt=plainPreview(stripAgentPrefix(it.message,it.title));
 const wh=document.createElement('span');wh.className='where';
 const wLabel=whereLabel(it);
 wh.hidden=wLabel==='未关联会话';
 wh.textContent=wLabel;
 const msg=document.createElement('span');msg.className='msg';
 msg.textContent=msgTxt;msg.hidden=!msgTxt;
 if(!wh.hidden&&!msg.hidden){const sep=document.createElement('span');sep.className='wsep';sep.textContent=':';sub.append(wh,sep,msg);}
 else sub.append(wh,msg);
 bodyEl.append(l1,sub);
 face.append(chk,ava,bodyEl);
 if(notice){const n=document.createElement('div');n.className='notice';n.textContent=notice;bodyEl.append(n);}
 // ZCode 通知态的「重启」是配套动作，多选时暂时收起，退出多选原位恢复。
 if(zcodeNotice){
  const rs=document.createElement('button');rs.className='btn warn zrestart';
  rs.style.marginTop='8px';
  rs.textContent='重启 ZCode';
  rs.onclick=(e)=>{e.stopPropagation();if(confirm('重启 ZCode 桌面？会中断它里面正在跑的其它轮次；重启后打开会话即可看到派发消息全文。'))act({cmd:'restartZcode'});};
  bodyEl.append(rs);
 }
 el.append(hl,hr,face);
 el.onclick=()=>{if(MULTI.on)toggleSel(it.id);else openChat(it.id);};
 el.onkeydown=(e)=>{if(e.key!=='Enter'&&e.key!==' ')return;e.preventDefault();
  if(MULTI.on)toggleSel(it.id);else openChat(it.id);};
 let sx=0,sy=0,gesture='',lastDx=0,lpTimer=null,lpFired=false,armed=false;
 let suppressClick=false,suppressTimer=null,settleTimer=null;
 const cancelLp=()=>{if(lpTimer){clearTimeout(lpTimer);lpTimer=null;}};
 const hideHints=()=>{hl.style.opacity='0';hr.style.opacity='0';};
 const clearArmed=()=>{armed=false;hl.classList.remove('armed');hr.classList.remove('armed');
  hlt.textContent='打开';hrt.textContent='已处理';};
 const swallowClick=()=>{suppressClick=true;if(suppressTimer)clearTimeout(suppressTimer);
  suppressTimer=setTimeout(()=>{suppressClick=false;},420);};
 const springBack=()=>{
  if(settleTimer)clearTimeout(settleTimer);
  face.style.transition='';face.style.transform='translateX(0px)';face.style.opacity='1';
  hideHints();clearArmed();
  settleTimer=setTimeout(()=>{face.style.transform='';face.style.opacity='';},260);
 };
 el.addEventListener('touchstart',(e)=>{
  if(MULTI.on||e.touches.length!==1)return;
  const t=e.touches[0];sx=t.clientX;sy=t.clientY;gesture='';lastDx=0;
  ACTIVE_CARD=el;lpFired=false;clearArmed();hideHints();
  if(settleTimer)clearTimeout(settleTimer);
  face.style.transition='none';
  lpTimer=setTimeout(()=>{if(ACTIVE_CARD!==el||gesture)return;
   lpFired=true;swallowClick();buzz(16);setMulti(true,it.id);},460);
 },{passive:true});
 el.addEventListener('touchmove',(e)=>{
  if(MULTI.on||ACTIVE_CARD!==el)return;
  const t=e.touches[0],dx=t.clientX-sx,dy=t.clientY-sy;lastDx=dx;
  if(!gesture&&Math.max(Math.abs(dx),Math.abs(dy))<8)return;
  if(!gesture){gesture=Math.abs(dx)>Math.abs(dy)?'x':'y';cancelLp();}
  if(gesture==='y')return;
  e.preventDefault();
  const lim=swipeOffset(dx);
  face.style.transform='translateX('+lim+'px)';
  const p=Math.min(1,Math.abs(dx)/SWIPE_MIN);
  hl.style.opacity=dx>0?String(.18+.82*p):'0';
  hr.style.opacity=dx<0?String(.18+.82*p):'0';
  const over=Math.abs(dx)>=SWIPE_MIN;
  if(over&&!armed){armed=true;(dx>0?hl:hr).classList.add('armed');
   if(dx>0)hlt.textContent='松手';else hrt.textContent='松手';buzz(10);}
  else if(!over&&armed)clearArmed();
  else if(over&&armed){
   hl.classList.toggle('armed',dx>0);hr.classList.toggle('armed',dx<0);
   hlt.textContent=dx>0?'松手':'打开';
   hrt.textContent=dx<0?'松手':'已处理';}
 },{passive:false});
 el.addEventListener('touchend',(e)=>{
  if(ACTIVE_CARD!==el)return;
  cancelLp();ACTIVE_CARD=null;
  const t=e.changedTouches[0],dx=t.clientX-sx,dy=t.clientY-sy;
  const wasLong=lpFired;lpFired=false;
  if(wasLong||MULTI.on){swallowClick();gesture='';return;}
  if(gesture!=='x'){face.style.transition='';face.style.transform='';clearArmed();hideHints();return;}
  swallowClick();
  const commit=Math.abs(dx)>=SWIPE_MIN&&Math.abs(dx)>Math.abs(dy)*1.1;
  if(commit&&dx<0){setTimeout(()=>{hideHints();clearArmed();},130);ackOne(it,el);}
  else if(commit){
   buzz(12);springBack();toast('正在打开 '+shortTitle(it)+'…');
   act({cmd:zcodeNotice?'raiseZcode':'open',id:it.id});
  }else springBack();
  gesture='';lastDx=0;
 },{passive:true});
 el.addEventListener('touchcancel',()=>{
  if(ACTIVE_CARD===el)ACTIVE_CARD=null;
  cancelLp();if(gesture==='x')swallowClick();lpFired=false;gesture='';springBack();
 },{passive:true});
 // 新的主动按下会解除上一手势的 click 防误触；手势自己补发的 click 没有新 pointerdown。
 el.addEventListener('pointerdown',()=>{suppressClick=false;
  if(suppressTimer)clearTimeout(suppressTimer);},{passive:true});
 // 滑动/长按后的合成 click 必须吃掉，否则右滑会顺便打开聊天页。
 el.addEventListener('click',(e)=>{
  if(suppressClick){e.stopPropagation();e.preventDefault();suppressClick=false;
   if(suppressTimer)clearTimeout(suppressTimer);}
 },true);
 return el;
}
// ---------- 聊天页：点卡片进入，打开即最新，旧记录上翻按页加载 ----------
)HTML") + QString::fromUtf8(R"HTML(function msgKey(m){return m.id||(m.at+'|'+m.role+'|'+(m.text||'').slice(0,80));}
let chatEchoSeq=0;
// 派发先上屏：不等回执，先把这条用户消息画进对话；真记录回来再替换 / 失败撤掉。
function chatEchoPush(text){
 const m={id:'echo-'+(++chatEchoSeq),role:'user',text:String(text||''),
  at:new Date().toISOString(),_echo:true};
 chatMsgs.push(m);chatIds.add(m.id);paintChat('append');
 return m.id;
}
function chatEchoDrop(id){
 const i=chatMsgs.findIndex(m=>m.id===id);
 if(i<0)return;
 chatMsgs.splice(i,1);chatIds.delete(id);paintChat('append');
}
// 手机上传的附件在正文里是「请查看文件：<PC 绝对路径>」——那是给 agent 按路径
// 读文件用的，对用户没意义。渲染时把这行摘掉，换成缩略图/附件条
// （2026-11-18 用户反馈：「不是局域网传输嘛，怎么是串路径」）。
// 两种行都摘：给 agent 的指令行（【附件】…）和路径行（请查看文件：…）。
)HTML") + QString::fromUtf8(R"HTML(const ATT_LINE_RE=/^(?:请查看文件：(.+)|【附件】.*)$/gm;
function toRelPath(p){
 if(!p)return '';
 // 正斜杠/反斜杠统一成 '/' 再比：present_files 给的是 d:/a/b.hwt，会话 project
 // 是 D:\a，以前把反斜杠整个删掉去比，前斜杠路径一条都过不了（2026-11-19）。
 let rel=String(p).replace(/\\/g,'/').trim();
 const root=chatProjectPath().replace(/\\/g,'/').replace(/\/+$/,'');
 if(/^[A-Za-z]:\//.test(rel)||rel[0]==='/'){
  if(!root||!rel.toLowerCase().startsWith(root.toLowerCase()+'/'))return '';
  rel=rel.slice(root.length+1);
 }
 return rel;
}
function splitAttLines(text){
 const files=[];
 const rest=(text||'').replace(ATT_LINE_RE,(m,p)=>{if(p&&p.trim())files.push(p.trim());return '';})
  .replace(/\n{3,}/g,'\n\n').trim();
 return {files:files,rest:rest};
}
// Agent 的产物清单由服务端解析好放在 m.files 里：[{rel,name,size}] 或 [{abs,name,size}]
)HTML") + QString::fromUtf8(R"HTML(// （native：lanChatFiles → FileRefs::mentionedPaths）。页面不再拿正则去正文里碰
// 路径，也不保存扩展名白名单的副本——只认服务端给的。
// 起因（2026-12-19 用户：DSH 的附件取不到）：以前这里一套 MSG_FILE_RE、产物面板
// 一套、宿主的 present 结果又各认各的，三套规则各管一段。DSH 的链接是
// [成片](<D:/…/孤峰系列（时钟居中）/…/成片.mp4>)——路径带括号，所以按 CommonMark
// 用尖括号包住——页面正则不认「<」，又把全角「（」当边界、「）」当路径字符，于是
// 每条都从括号中间切开：rel=时钟居中）/孤峰3D/… → 404 →「取不到这个文件」。
function bubble(m){
 // 系统信息行（工具调用/后台任务）：不是对话气泡，灰色一行，别占半屏。
 if(m.role==='system'){
  const s=document.createElement('div');s.className='bubsys';
  const tx=document.createElement('span');tx.className='t';tx.textContent=m.text||'';
  s.append(tx);
  if(m.at){const t=document.createElement('span');t.className='bt';
   t.textContent=hhmm(m.at);s.append(t);}
  return s;
 }
 const isUser=m.role==='user';
 // 手机传的附件：正文里那几行「请查看文件：<PC 路径>」是给 agent 读文件的，
 // 对用户没意义 —— 摘掉，换成缩略图/文件条（2026-11-18 用户反馈）。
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
   const rel=toRelPath(p);
   // 工作区外的绝对路径（inbox 恰好不在项目里、或用户贴的是别处文件）：
   // 也走下载路由，别退化成不可点的 '#'。
   const norm=String(p||'').replace(/\\/g,'/').trim();
   const abs=(/^[A-Za-z]:\//.test(norm)||norm[0]==='/')?norm:'';
   const isImg=/\.(png|jpe?g|gif|webp|bmp)$/i.test(name);
   const a=document.createElement('a');
   a.className=isImg?'bubatt img':'bubatt';
   if(rel||abs){a.href=fpUrl(null,rel||undefined,abs||undefined);
    // 图片是「看」不是「下」（用户 2026-11-22）：点一下弹大图，
    // 想存再从浮层里点「保存到手机」。下载属性也去掉，
    // 否则长按/中键仍会跳过查看直接落盘。
    if(isImg){a.onclick=e=>{e.preventDefault();openImgView(a.href,name);};}
    else{a.setAttribute('download','');
     a.onclick=e=>{e.preventDefault();saveFile(a.href,a);};}}
   else{a.href='#';a.onclick=e=>e.preventDefault();}
   if(isImg){
    const im=document.createElement('img');im.src=a.href;im.alt=name;
    // 图坏了（读不到/已删）退回文件条，别留个破图方块。
    im.onerror=()=>{a.className='bubatt';a.replaceChildren();
     // 退化成文件行了：这时点一下就该是下载（看不了的图
     // 再弹一个空查看器没意义）。
     a.removeAttribute('download');
     a.setAttribute('download','');
     a.onclick=e=>{e.preventDefault();saveFile(a.href,a);};
     const ic=document.createElement('span');ic.className='ic';ic.innerHTML=ATT_ICON;
     const nm=document.createElement('b');nm.textContent=name;a.append(ic,nm);};
    a.append(im);
   }else{
    const ic=document.createElement('span');ic.className='ic';ic.innerHTML=ATT_ICON;
    const nm=document.createElement('b');nm.textContent=name;
    const dl=document.createElement('span');dl.className='dl';dl.textContent='下载到手机';
    a.append(ic,nm,dl);
   }
   box.append(a);
  });
  d.append(box);
 }
 if(!isUser){
  // 清单由服务端合成并逐个到磁盘上核实过（lanChatFiles）：宿主摆出来的
  // （present_files / DSH deliverables）在前，正文里提到的补在后面；不存在的、
  // 类型不许下的不会出现在这里，所以没有「点了才知道取不到」的卡。
  const files=[],seen=new Set();
  (m.files||[]).forEach(f=>{
   const rel=f&&typeof f.rel==='string'?f.rel:'';
   const abs=f&&typeof f.abs==='string'?f.abs:'';
   const key=rel||abs;
   if(!key||seen.has(key))return;
   seen.add(key);
   files.push({rel:rel,abs:abs,name:f.name||(rel||abs).split('/').pop()});
  });
  if(files.length){
   const box=document.createElement('div');box.className='bubfiles';
   files.slice(0,8).forEach(f=>{
    const a=document.createElement('a');
    a.className='bubfile';
    a.href=fpUrl(null,f.rel,f.abs);
    a.setAttribute('download','');
    a.onclick=e=>{e.preventDefault();saveFile(a.href,a);};
    const ic=document.createElement('span');ic.className='ic';ic.innerHTML=ATT_ICON;
    const nm=document.createElement('b');nm.textContent=f.name;
    const dl=document.createElement('span');dl.className='dl';dl.textContent='下载到手机';
    a.append(ic,nm,dl);
    box.append(a);
   });
   d.append(box);
  }
 }
 if(m.at){const t=document.createElement('span');t.className='bt';
  t.textContent=hhmm(m.at);d.append(t);}
 return d;
}
// 底部实时行：OpenSquilla 一轮能跑四十分钟，transcript 里这期间没有新行，页面
// 只剩旧消息＝「半天没动静」（用户 2026-11-20 报）。native 把进行中那张卡的活动
// 回声（思考中/调用工具…）和本轮已跑时长塞进 live，这里原位改文字不重排版。
function renderLive(){
  const list=$('chatList');if(!list)return;
  let el=list.querySelector('.bublive');
  const live=chatLive;
  if(!live||!live.text){if(el)el.remove();return;}
  if(!el){
    el=document.createElement('div');el.className='bubsys bublive';
    const dot=document.createElement('span');dot.className='dot';
    const t=document.createElement('span');t.className='t';
    const bt=document.createElement('span');bt.className='bt';
    el.append(dot,t,bt);
    list.append(el);
  }
  el.querySelector('.t').textContent=live.text;
  el.querySelector('.bt').textContent=live.at?hhmm(live.at):'';
  if(list.lastElementChild!==el)list.append(el);
  if(chatAtBottom)list.scrollTop=list.scrollHeight;
}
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
     act({cmd:'answer',id:chatId,requestId:req.id,outcome:outcome});};
    return b;};
   row.append(mk('允许','allowed-once',true),mk('拒绝','rejected',false));
   d.append(row);
   // 回执行：失败原因写在卡上（原来只飘页顶 notice，滚动后看不见）。
   const st=document.createElement('div');st.className='reqstate';st.hidden=true;
   d.append(st);d._reqState=st;
  }
 }else{
  head.textContent='❓ 等你选方案';d.append(head);
  if(!req.answerable){
   (req.questions||[]).forEach(q=>{
    const qd=document.createElement('div');qd.className='reqq';
    const qt=document.createElement('div');qt.className='reqqt';
    qt.textContent=q.question||q.header||'';qd.append(qt);
    (q.options||[]).forEach(o=>{const od=document.createElement('div');
     od.className='reqopt';od.textContent='· '+o.label;qd.append(od);});
    d.append(qd);
   });
  }else{
   // B2：可答——每题一列按钮，点即提交；选项不够时给「自定义」输入。
   const sel={};const custom={};
   (req.questions||[]).forEach(q=>{
    const qd=document.createElement('div');qd.className='reqq';
    const qt=document.createElement('div');qt.className='reqqt';
    qt.textContent=q.question||q.header||'';qd.append(qt);
    sel[q.id]=new Set();
    (q.options||[]).forEach(o=>{
     const b=document.createElement('button');b.className='reqbtn';
     b.textContent=o.label;
     if(o.description){b.title=o.description;}
     b.onclick=()=>{
      if(q.multi_select){sel[q.id].has(o.label)?sel[q.id].delete(o.label):sel[q.id].add(o.label);}
      else{sel[q.id]=new Set([o.label]);custom[q.id]='';renderReqBtns(qd,q,sel,custom);}
      renderReqBtns(qd,q,sel,custom);
     };
     qd.append(b);
    });
    const ci=document.createElement('input');ci.className='reqcustom';
    ci.type='text';ci.placeholder='或自己写一个回答…';
    ci.oninput=()=>{custom[q.id]=ci.value;
     if(ci.value.trim()){sel[q.id].clear();renderReqBtns(qd,q,sel,custom);}};
    qd.append(ci);
    d.append(qd);
    renderReqBtns(qd,q,sel,custom);
   });
   const send=document.createElement('button');send.className='btn primary reqsend';
   send.textContent='提交回答';
   send.onclick=()=>{
    const batch=(req.questions||[]).map(q=>({id:q.id,
     selected:[...(sel[q.id]||[])],
     ...(String(custom[q.id]||'').trim()?{custom:String(custom[q.id]).trim()}:{}),
    }));
    if(batch.some(a=>!a.selected.length&&!a.custom)){
     reqState(d,'每个问题都要选一项或写一句');return;}
    send.disabled=true;send.textContent='已提交，等确认…';
    act({cmd:'answer',id:chatId,requestId:req.id,answers:batch});
   };
   d.append(send);
   const st=document.createElement('div');st.className='reqstate';st.hidden=true;d.append(st);
   d._reqState=st;
  }
 }
 const hint=document.createElement('div');hint.className='reqhint';
 hint.textContent=!req.answerable?'暂在宿主界面应答（内联应答未开启）'
   :(req.kind==='approval'?'允许/拒绝直接生效——等于替你在电脑上点了按钮'
   :'点选项后提交——等于替你在电脑 DSH 界面里点了按钮');
 d.append(hint);
 return d;
}
// 选中态渲染：高亮所选按钮（纯文本比对，重建不丢状态：状态在 sel/custom 里）。
function renderReqBtns(qd,q,sel,custom){
 qd.querySelectorAll('.reqbtn').forEach((b,i)=>{
  const o=(q.options||[])[i];if(!o)return;
  b.classList.toggle('on',(sel[q.id]||new Set()).has(o.label));
 });
}
function reqState(card,msg){
 const el=card._reqstate||(card.parentElement&&card.parentElement._reqstate);
 if(el){el.hidden=false;el.textContent=msg;}
}
// 应答失败回执：把原因写进**对应那张卡**并恢复按钮（能重试）。卡片每次重绘
// 都重建，所以由 renderChatFrame 每帧调用，按 dataset.reqId 找卡。
function applyAnswerFailure(){
 const d=(STATE||{}).dispatch||{};
 if(!d.noticeRequest||d.noticeId!==chatId)return;
 const card=[...document.querySelectorAll('.reqcard')]
  .find(c=>c.dataset.reqId===d.noticeRequest);
 if(!card)return;
 if(card._reqState){card._reqState.hidden=false;
  card._reqState.textContent=d.notice||'提交失败，请重试';
  card._reqState.style.color='var(--danger)';}
 card.querySelectorAll('.reqbtn').forEach(b=>{b.disabled=false;});
}
function maybeAutoLoad(){
 const list=$('chatList');
 if(chatHasMore&&!chatLoading&&chatId&&
    list.scrollHeight<=list.clientHeight+80){
  chatLoading=true;
  const ld=$('chatLoad');if(ld)ld.textContent='正在加载更早的记录…';
  fetchTranscript(chatMsgs.length,'older');
 }
}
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
  e.textContent=(chatMeta.supported===false)
   ?(chatMeta.error||'暂不支持聊天记录查看'):'这条会话还没有对话记录';
  list.append(e);
 }
 chatMsgs.forEach(m=>list.append(bubble(m)));
 (chatMeta.requests||[]).forEach(req=>list.append(requestCard(req)));
 renderLive();
 if(mode==='init'){
  list.scrollTop=list.scrollHeight;chatAtBottom=true;$('chatNew').hidden=true;
  // 刚解除隐藏的元素布局可能下一帧才落定：双 rAF 兜底再定位。
  requestAnimationFrame(()=>{list.scrollTop=list.scrollHeight;
   requestAnimationFrame(()=>{list.scrollTop=list.scrollHeight;});});
 }else if(mode==='prepend'){
  list.scrollTop=prevTop+(list.scrollHeight-prevH);
 }else{
  if(chatAtBottom){list.scrollTop=list.scrollHeight;$('chatNew').hidden=true;}
  else{$('chatNew').hidden=false;}
 }
 maybeAutoLoad();
}
// ---------- 底部 composer：自增高 / 字符计数 / 发送态 / 状态行 ----------
// 手机页只有会话聊天一个面，前缀传空串（id 即 chatText/chatSend/…）。
const C_MAX=4000;  // 派发正文软上限：native 侧另有守卫，这里只提前提醒
const C_PLANE_SVG='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 12l16-7-6.3 16-2.9-6.4L4 12Z"/></svg>';
const C_SPIN_SVG='<svg class="cspin" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round"><path d="M12 3a9 9 0 1 1-9 9"/></svg>';
// 运行中：同一颗键变「停止生成」（实心方块，与桌面两端同款）。
)HTML") + QString::fromUtf8(R"HTML(const C_STOP_SVG='<svg viewBox="0 0 24 24" fill="currentColor"><rect x="7" y="7" width="10" height="10" rx="2"/></svg>';
// ---------- 附件：多选队列 / 串行上传 / 进度 / 附件条 ----------
// 手机这条是**真的把字节传上来**：PC 落盘进会话目录、回来绝对路径，发送时
// 拼进派发正文（agent 按路径读）。桌面端相反——本机路径直接引用，不复制。
// 流式上传：字节边收边写盘，内存不随大小涨，所以前端不再卡体积（8GB 兜底防误传）。
const ATT_MAX=8*1024*1024*1024;
const ATT_ICON='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M14 3v5h5"/><path d="M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 2-2V8l-5-5Z"/></svg>';
const ATTS={};  // prefix -> [{id,name,size,path,url(图片预览 blob)}]
function attList(p){return ATTS[p]||(ATTS[p]=[]);}
function attHas(p){return attList(p).length>0;}
function attFmt(n){
)HTML") + QString::fromUtf8(R"HTML( if(n<1024)return n+'B';
 if(n<1048576)return (n/1024).toFixed(1)+'KB';
 return (n/1048576).toFixed(1)+'MB';
}
function attIcon(){
 const ic=document.createElement('span');ic.className='ic';
 ic.innerHTML=ATT_ICON;return ic;
}
function attRender(p){
 const box=$(p+'chatAtts');if(!box)return;
 box.replaceChildren();
 attList(p).forEach(a=>{
  const el=document.createElement('div');el.className='catt';
  if(a.url){
   const im=document.createElement('img');im.src=a.url;im.alt='';
   // 解码失败（改后缀/坏图）退回文档图标，别留一个破图方块。
   im.onerror=()=>im.replaceWith(attIcon());
   el.appendChild(im);
  }else el.appendChild(attIcon());
  const nm=document.createElement('b');nm.textContent=a.name;el.appendChild(nm);
  const sz=document.createElement('i');sz.textContent=attFmt(a.size);
  el.appendChild(sz);
  const x=document.createElement('button');x.className='x';x.textContent='×';
  x.setAttribute('aria-label','移除附件 '+a.name);
  x.onclick=()=>attDrop(p,a.id);
  el.appendChild(x);box.appendChild(el);
 });
 box.hidden=!attHas(p);
 cSync(p);
 if(p==='')draftTouch();  // 附件增删也进草稿（重进会话还在）
}
function attDrop(p,id){
 const list=attList(p),i=list.findIndex(a=>a.id===id);
 if(i<0)return;
 if(list[i].url)URL.revokeObjectURL(list[i].url);
 list.splice(i,1);attRender(p);
}
function attClear(p){
 attList(p).forEach(a=>{if(a.url)URL.revokeObjectURL(a.url);});
 ATTS[p]=[];attRender(p);
}
// ---------- 输入框草稿（文本 + 附件）----------
// 用户 2027-01-02：退出会话再回来，输入框里写了一半的字和已传附件不能没了。
// 按会话（sess:<exe>|<id> / work:<待办 id>）存 localStorage；发送成功/命令执行
// 成功才清。附件本身已在电脑落盘，草稿只记元数据，图片重进时用 /m/file 预览。
function chatDraftKeyOf(kind,id,meta){
 if(kind==='session')return 'sess:'+String((meta&&meta.exe)||'')+'|'+String(id||'');
 return 'work:'+String(id||'');
}
function draftSnapshot(){
 const ta=$('chatText');
 const atts=attList('').map(a=>({
  id:a.id||'',name:a.name||'',size:a.size||0,path:a.path||'',
  text:(a.text&&a.text.length<=20000)?a.text:'',image:!!a.image}));
 return {text:ta?ta.value:'',atts};
}
function draftPrune(){
 const keys=Object.keys(CHAT_DRAFTS);
 if(keys.length<=40)return;
 keys.sort((a,b)=>((CHAT_DRAFTS[a]&&CHAT_DRAFTS[a].savedAt)||0)
  -((CHAT_DRAFTS[b]&&CHAT_DRAFTS[b].savedAt)||0));
 while(keys.length>40)delete CHAT_DRAFTS[keys.shift()];
}
function draftPersistNow(){
 try{draftPrune();localStorage.setItem(CHAT_DRAFT_STORE,JSON.stringify(CHAT_DRAFTS));}
 catch(_){/* 隐私模式/配额满：至少内存里这次会话还留着 */}
}
function draftWrite(){
 if(DRAFT_SUSPEND>0||!chatDraftKey)return;
 const s=draftSnapshot();
 if(s.text.trim()||s.atts.length){s.savedAt=Date.now();CHAT_DRAFTS[chatDraftKey]=s;}
 else delete CHAT_DRAFTS[chatDraftKey];
}
function draftTouch(){
 draftWrite();
 if(draftPersistTimer)return;
 draftPersistTimer=setTimeout(()=>{draftPersistTimer=0;draftPersistNow();},200);
}
function draftFlush(){
 draftWrite();
 if(draftPersistTimer){clearTimeout(draftPersistTimer);draftPersistTimer=0;}
 draftPersistNow();
}
function draftRestore(){
 if(!chatDraftKey)return;
 const d=CHAT_DRAFTS[chatDraftKey];
 if(!d)return;
 DRAFT_SUSPEND++;
 try{
  cValue('',String(d.text||''));
  const list=attList('');list.length=0;
  (Array.isArray(d.atts)?d.atts:[]).forEach(a=>{
   if(!a||!a.path)return;
   const item={id:a.id||a.path,name:a.name||'附件',size:a.size||0,path:a.path,
    text:a.text||'',image:!!a.image,url:''};
   if(item.image){try{item.url=fpUrl(item.name);}catch(_){}}
   list.push(item);
  });
  attRender('');
 }finally{DRAFT_SUSPEND--;}
}
// 附件 → 派发正文：每行一个「请查看文件：<PC 绝对路径>」。agent 读的是路径，
// 所以正文可以完全由附件构成（只发文件不写字也成立）。
// 附件正文：**必须**带一条"先读再答、不许猜"的指令。只给路径时 agent 经常
// 拿不到内容就开始编（2026-11-18 用户点出这个根因：我拿到路径没读图就猜了
// 两轮）。路径本身还是必要的——宿主 CLI 只吃文本，读文件要它自己调 Read。
function attText(p){
 const list=attList(p);
 if(!list.length)return '';
 // 小文本文件上传时服务端已经把内容带回来了（a.text）：直接内联，agent 想
 // "没读就编"都没有机会。图片/大文件只能给路径 + 强制 Read 的指令。
 const inline=list.filter(a=>a.text);
 const byPath=list.filter(a=>!a.text);
 const parts=[];
 if(inline.length){
  parts.push('【附件】以下 '+inline.length+' 份文本内容已直接附在正文里，直接据此回答：');
  inline.forEach(a=>parts.push('--- '+a.name+' ---\n'+a.text));
 }
 if(byPath.length){
  parts.push('【附件】'+byPath.length+' 个文件已保存在本机。请先用 Read 工具逐个读取'
   +'文件内容再回答；读不到或读取失败就直接说明，不要凭文件名或路径猜测内容。');
  byPath.forEach(a=>parts.push('请查看文件：'+a.path));
 }
 return parts.join('\n');
}
// 上传定位：能拿待办 id 就带上；从派发页直接进会话没有待办 id，必须把
// session/project/exe 一起带上——否则 native 侧按待办查不到，只能回 404
// （这条路径在改之前是坏的）。
function attMeta(id){
 const m={};
 if(id)m.id=id;
 if(chatKind==='session'){
  m.session=chatSession||'';m.project=chatProjectPath();m.exe=chatExe||'';
 }
 return m;
}
function attUrl(id){
 let q='/m/upload?id='+encodeURIComponent(id||'');
 if(chatKind==='session')
  q+='&session='+encodeURIComponent(chatSession||'')
    +'&project='+encodeURIComponent(chatProjectPath())
    +'&exe='+encodeURIComponent(chatExe||'');
 return q;
}
function attPostJson(url,obj){
 return new Promise((res,rej)=>{
  const x=new XMLHttpRequest();
  x.open('POST',url,true);
  x.setRequestHeader('X-Requested-With','fetch');
  x.setRequestHeader('Content-Type','application/json');
  x.timeout=30000;
  x.onload=()=>{
   let j={};try{j=JSON.parse(x.responseText);}catch(_){}
   if(x.status>=200&&x.status<300)res(j);
   else rej(new Error(j.error||('HTTP '+x.status)));
  };
  x.onerror=()=>rej(new Error('连不上电脑'));
  x.ontimeout=()=>rej(new Error('等待电脑响应超时'));
  x.send(JSON.stringify(obj));
 });
}
function attPutChunk(uploadId,index,blob){
 return new Promise((res,rej)=>{
  const x=new XMLHttpRequest();
  x.open('PUT','/m/upload/chunk?upload='+encodeURIComponent(uploadId)
   +'&index='+index,true);
  x.setRequestHeader('X-Requested-With','fetch');
  x.setRequestHeader('Content-Type','application/octet-stream');
  x.timeout=180000;
  x.onload=()=>{
   let j={};try{j=JSON.parse(x.responseText);}catch(_){}
   if(x.status>=200&&x.status<300&&j.ok)res(j);
   else rej(new Error(j.error||('HTTP '+x.status)));
  };
  x.onerror=()=>rej(new Error('连不上电脑'));
  x.ontimeout=()=>rej(new Error('分片传输超时'));
  x.send(blob);
 });
}
// 大文件：切片 + 多路并发 + 单片重试 + 缺片补传。
// 为什么并发：单个 TCP 流吃不满手机上行，几条一起才跑得满 WiFi。
// 为什么按片重试：8MB 一片重传代价小，整文件重来在弱网下基本传不完。
// 并发数按链路自适应：4 路起步，链路快（首片 <0.8s）加到 6 路，慢链路减到 2 路
// ——写死 4 路在弱 WiFi 上只是多抢带宽、在千兆上又吃不满。
async function attUploadChunked(meta,f,onp){
 const init=await attPostJson('/m/upload/init',
  Object.assign({},meta,{name:f.name,size:f.size,type:f.type||''}));
 if(!init.ok)throw new Error(init.error||'初始化失败');
 const uploadId=init.uploadId,chunkSize=init.chunkSize||(8*1024*1024),
       chunks=init.chunks;
 const queue=[];
 for(let i=0;i<chunks;i++)queue.push(i);
 let sent=0;
 const sliceOf=i=>{
  const s=i*chunkSize,e=Math.min(s+chunkSize,f.size);
  return f.slice(s,e);
 };
 const worker=async()=>{
  while(queue.length){
   const i=queue.shift();
   let err=null;
   for(let t=0;t<3;t++){
    try{await attPutChunk(uploadId,i,sliceOf(i));err=null;break;}
    catch(e){err=e;await new Promise(r=>setTimeout(r,300*(t+1)));}
   }
   if(err)throw err;
   sent++;onp(sent/chunks);
  }
 };
 // 先 4 路；首片耗时快就补到 6 路，慢就只留 2 路（弱网并发多只会互相抢）。
 const t0=Date.now();
 const first=worker();
 await new Promise(r=>setTimeout(r,900));
 const extra=(Date.now()-t0)<800?2:0;
 const rest=extra?[worker(),worker()]:[];
 await Promise.all([first].concat(rest));
 let fin=await attPostJson('/m/upload/done',{uploadId});
 // 服务端回 missing：只补这几片再合并一次，不用从头传。
 if(!fin.ok&&Array.isArray(fin.missing)&&fin.missing.length){
  for(const i of fin.missing)await attPutChunk(uploadId,i,sliceOf(i));
  fin=await attPostJson('/m/upload/done',{uploadId});
 }
 if(!fin.ok)throw new Error(fin.error||'合并失败');
 return fin;
}
// fetch 拿不到上传进度，只能 XHR。
function attPost(url,file,onp){
 return new Promise((res,rej)=>{
  const x=new XMLHttpRequest();
  x.open('POST',url,true);
  x.setRequestHeader('X-Requested-With','fetch');
  x.setRequestHeader('X-AgentRMC-Filename',encodeURIComponent(file.name));
  x.setRequestHeader('Content-Type','application/octet-stream');
  x.timeout=120000;
  if(x.upload)x.upload.onprogress=e=>{
   if(e.lengthComputable)onp(e.loaded/e.total);};
  x.onload=()=>{
   let j={};try{j=JSON.parse(x.responseText);}catch(_){}
   if(x.status>=200&&x.status<300&&j.path)res(j);
   else rej(new Error(j.error||('HTTP '+x.status)));
  };
  x.onerror=()=>rej(new Error('连不上电脑'));
  x.ontimeout=()=>rej(new Error('上传超时'));
  x.send(file);
 });
}
let attBusy=false;
async function attUpload(files){
 if(!chatCanDispatch||!chatId)return;
 const arr=Array.prototype.slice.call(files||[]);
 if(!arr.length)return;
 if(attBusy){cNotice('','上一批还在传，稍等一下','bad');return;}
 attBusy=true;
 const url=attUrl(chatKind==='session'?'':chatId);
 let okN=0,skipN=0,failN=0;
 for(let i=0;i<arr.length;i++){
  const f=arr[i];
  if(f.size>ATT_MAX){skipN++;continue;}
  $('chatUp').hidden=false;
  $('chatUpLabel').textContent=(arr.length>1?('('+(i+1)+'/'+arr.length+') '):'')
   +f.name;
  $('chatUpFill').style.width='0%';
  try{
   const prog=r=>{$('chatUpFill').style.width=(r*100).toFixed(0)+'%';};
   // 小文件单请求最省事（少两次往返）；大文件切片并发，才能跑满上行。
   const j=(f.size>8*1024*1024)
    ? await attUploadChunked(attMeta(chatKind==='session'?'':chatId),f,prog)
    : await attPost(url,f,prog);
   attList('').push({id:j.path,name:j.name||f.name,size:f.size,path:j.path,
    text:j.text||'',   // 小文本文件服务端已把内容带回来，派发时直接内联
    image:/^image\//i.test(f.type),
    url:/^image\//i.test(f.type)?URL.createObjectURL(f):''});
   okN++;
  }catch(e){failN++;cNotice('','上传失败 '+f.name+'：'+(e.message||e),'bad');}
 }
 $('chatUp').hidden=true;$('chatUpFill').style.width='0%';
 attRender('');
 if(okN&&!failN)cNotice('','已附上 '+okN+' 个文件'
  +(skipN?('（'+skipN+' 个超过 8GB，没传）'):''),'good');
 else if(skipN&&!failN)cNotice('','文件超过 8GB，传不了','bad');
 attBusy=false;
}
// ---------- 电脑上的文件（会话 inbox）：列表 + 下载 ----------
// 手机只能看到「会话 inbox」一个目录：手机传上来的、电脑上 Ctrl+V 粘的图都
// 落在那里，所以这份列表天然就是「这次对话相关的文件」。下载用 <a download>
// 同源跳转，设备令牌 cookie 自动带上；路由侧只认 basename，跳不出 inbox。
const FP_ICON='<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M14 3v5h5"/><path d="M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 2-2V8l-5-5Z"/></svg>';
let fpOpen=false;
// rel 有值＝下工作区里的产物（scope=project，服务端做 canonical + 白名单）；
// 否则按 inbox 里的 basename 下。
function fpUrl(name,rel,abs){
 let q='?id='+encodeURIComponent(chatKind==='session'?'':chatId);
 if(chatKind==='session')
  q+='&session='+encodeURIComponent(chatSession||'')
    +'&project='+encodeURIComponent(chatProjectPath());
 if(chatExe)q+='&exe='+encodeURIComponent(chatExe);
 if(rel)q+='&scope=project&rel='+encodeURIComponent(rel);
 else if(abs)q+='&scope=abs&abs='+encodeURIComponent(abs);
 else if(name)q+='&name='+encodeURIComponent(name);
 // 三种来源都算「取一个文件」：以前 abs 漏在判断外，项目外的产物会拼成
 // /m/files?...&scope=abs——那是**列表**路由，直接 404，页面只能报「文件不在」
 // （2026-11-20 用户：文件明明在桌面上）。单点修在这，别在调用处绕。
 return '/m/'+((name||rel||abs)?'file':'files')+q;
}
// 下载统一入口。文件可能已经被移走/删掉：直接 <a download> 的话，浏览器会把
// 那条 404 也存下来，叫 file.txt（用户 2026-11-20 第三次报同一个症状）。
// 这里先 HEAD 探活：200 才跳转，文件名由服务端 Content-Disposition 给；
// 探不到就在页面上说清楚。**新增下载入口也只准走这里**（见下载契约文档）。
// 图片查看：点一下先看大图，不直接下载（用户 2026-11-22）。
// 下载仍走 saveFile：浮层里的「保存到手机」才真落盘，
// 这样下载契约（HEAD 探活 → 404 只 toast）一字不改。
let ivUrl='';
function openImgView(url,name){
 if(!url||url==='#')return;
 ivUrl=url;
 $('ivName').textContent=name||'';
 const st=$('ivStage');st.replaceChildren();
 const im=document.createElement('img');im.src=url;im.alt=name||'';
 // 图不在了（删了/移走了）：直接说清楚，不给破图。
 im.onerror=()=>{st.replaceChildren();
  const e=document.createElement('div');e.className='iverr';
  e.textContent='这张图取不到了（可能已在电脑上删除或移走）';
  st.append(e);};
 st.append(im);
 $('imgView').hidden=false;
}
function closeImgView(){$('imgView').hidden=true;$('ivStage').replaceChildren();ivUrl='';}
// ---------- 下载进度 ----------
// 页面自己下的文件（≤DL_MAX）在这里排队、按字节报进度、可取消。
// 以前 32~256MB 走 4 路并行，某一路**整段下完**才 toast 一次「下载中 25%」：
// 只有 0/25/50/75 四个台阶，中间 toast 还会超时消失；更小的和更大的在页面里
// 干脆没有进度（用户 2026-12-13：优化局域网附件下载的进度显示）。
// 分工：超过 DL_PAR 且服务端宣传 Range → 4 路并行（单条 TCP 流在 WiFi 上
// 吃不满带宽）；其余单连接。再大的交给浏览器下载，不把文件整份搬进内存。
// 一次只下一个：4 路已经吃满带宽，几个文件同时下只会让每个都像卡住。
const DL={cur:null,q:[]};
const DL_MAX=256*1024*1024;
const DL_PAR=32*1024*1024;
const DL_SHOW=250;      // 这么快就下完的不亮浮层：小文件一点就好，闪一下反而像出错
let dlShowT=0,dlHideT=0;
function downloadAt(u){
 const a=document.createElement('a');
 a.href=u;a.setAttribute('download','');a.rel='noopener';
 document.body.append(a);a.click();a.remove();
}
// 链接上的文件名：探活之前先拿它占位（真实名字随后由服务端给，如无后缀的
// 图标包会补 .zip）。
function dlGuessName(url){
 const m=/[?&](?:name|rel|abs)=([^&]+)/.exec(url||'');
 if(!m)return '';
 let p=m[1];
 try{p=decodeURIComponent(p);}catch(e){}
 return p.split(/[\\/]/).pop()||p;
}
// 文件名一行：主体可以打省略号，扩展名永远留在行尾。切分只在渲染时做一次，
// 整个名字仍在 DOM 里——读屏、查找、复制拿到的都是全名。
function dlSetName(n){
 const box=$('dlName');box.replaceChildren();
 const dot=n.lastIndexOf('.'),cut=(dot>0&&n.length-dot<=13)?dot:n.length;
 const stem=document.createElement('i');stem.textContent=n.slice(0,cut);
 box.append(stem,document.createTextNode(n.slice(cut)));
}
function dlRate(n){
 return n>=1048576?(n/1048576).toFixed(1)+'MB/s':Math.round(n/1024)+'KB/s';
}
function dlSay(text){$('dlSay').textContent=text;}
)HTML") + QString::fromUtf8(R"HTML(// 把当前这一份的进度画到浮层上。百分比向下取整、封顶 99：没拼完就不显示 100。
function dlPaint(job){
 const bar=$('dlBar');
 let text='';
 if(job.phase==='probe'||job.phase==='handoff')bar.removeAttribute('value');
 else bar.value=job.phase==='get'?Math.min(99,Math.floor(job.got*100/job.len)):100;
 if(job.phase==='get'){
  text=Math.min(99,Math.floor(job.got*100/job.len))+'%';
  // 速度取最近 ~2.5s 的滑动窗口：只看相邻两次进度的瞬时值会乱跳。断流时
  // h[0] 停在断流前的采样上，速度自然衰减到 0，不会一直挂着旧值。
  const now=Date.now(),h=job.hist;
  h.push([now,job.got]);
  while(h.length>2&&now-h[1][0]>2500)h.shift();
  const span=(now-h[0][0])/1000;
  if(span>=0.4){
   const sp=(job.got-h[0][1])/span;
   text+=' · '+dlRate(sp);
   // 剩余时间等采样满 1 秒再报：刚起步那一下的瞬时值偏小，会先报个大数再掉。
   if(sp>0&&span>=1){
    const left=Math.ceil((job.len-job.got)/sp);
    if(left<3600)
)HTML") + QString::fromUtf8(R"HTML(     text+=' · 剩余 '+(left<60?left+' 秒':Math.floor(left/60)+' 分 '+(left%60)+' 秒');
   }
  }
 }else if(job.phase==='probe')text='正在连接电脑…';
 else if(job.phase==='save')text='正在保存…';
 else if(job.phase==='done')text='已保存到手机';
 else if(job.phase==='handoff')text=job.note||'已交给浏览器下载';
 if(DL.q.length)text+=' · 还有 '+DL.q.length+' 个';
 $('dlStat').textContent=text;
}
// 刷新节流：XHR 的进度事件每条流每 50ms 一次，4 路就是每秒几十次。
function dlGot(job,n){
 job.got+=n;
 const now=Date.now();
 if(job.shown&&now-job.paint>=150){job.paint=now;dlPaint(job);}
}
function dlReveal(job,force){
 // 过了 DL_SHOW 才真亮；已经结束的（force）直接亮，比如「已交给浏览器下载」。
 if(DL.cur!==job||(!force&&!job.live))return;
 clearTimeout(dlShowT);clearTimeout(dlHideT);
 const h=$('dlHud');
 if(!job.shown){job.shown=true;job.hist=[[Date.now(),job.got]];}
 dlPaint(job);
 h.hidden=false;
 void h.offsetWidth;       // 先按「没亮」排一帧，淡入过渡才走得起来
 h.classList.add('on');
 document.body.classList.add('dling');
}
function dlPhase(job,p){
 job.phase=p;
 if(job.name)dlSetName(job.name);
 $('dlCancel').hidden=!(p==='probe'||p==='get');
 if(p==='handoff')dlReveal(job,true);
 else if(job.shown)dlPaint(job);
}
async function dlRun(job){
 const url=job.url;
 try{
  const r=await fetch(url,{method:'HEAD',cache:'no-store',signal:job.ctrl.signal});
  if(r.status===401){showPair();return;}
  if(r.ok){
   const len=+(r.headers.get('Content-Length')||0);
   const ranges=r.headers.get('Accept-Ranges')||'';
   const name=cdName(r.headers);
   // 落盘的 Blob 带上服务端声明的类型。安卓下载器按「声明的类型」核对扩展名
   // （AOSP Helpers.chooseExtensionFromFilename）：类型与扩展名对不上就改名。
   // 服务端给的类型保证与扩展名自洽（FileRefs::contentTypeFor），页面原样透传；
   // 不要交出一个无类型的 Blob——无类型会被当成通用类型再去猜。
   job.mime=((r.headers.get('content-type')||'').split(';')[0]||'').toLowerCase();
   // 页面自己下，进度能报到字节。前提是拿得到文件名：Blob 下载没法再让
   // 服务端给名字。拿不到、或超过 DL_MAX，还是交给浏览器按 disposition 落盘。
   if(len>0&&len<=DL_MAX&&name){
    job.len=len;job.name=name;
    dlPhase(job,'get');
    let blob=await (len>DL_PAR&&/bytes/.test(ranges)
     ?dlParallel(job):dlPart(job,''));
    if(blob.size!==len)throw new Error('size mismatch');
    if(job.mime&&!blob.type)blob=new Blob([blob],{type:job.mime});
    job.live=false;       // 到落盘这一步就没有可取消的东西了
    dlPhase(job,'save');
    dlSave(blob,name);
    dlPhase(job,'done');
    dlSay(name+' 已保存到手机');
    return;
   }
   job.note=len>DL_MAX?'文件较大，已交给浏览器下载':'已交给浏览器下载';
   downloadAt(url);dlPhase(job,'handoff');dlSay(job.note);return;
  }
  // 文件在电脑上、但不是能下到手机的类型（扩展名不在白名单；无后缀的连文件头
  // 也认不出）：服务端在 HEAD 应答头里说明（HEAD 没有 body）。说真话，别往下
  // 走「可能已移动或删除」——那句话把 2026-12-12 的无后缀图标包整个带偏了。
  if((r.headers.get('x-agentrmc-error')||'')==='file_refused'){
   toast('这个文件在电脑上，但不是能下载到手机的类型');return;}
  // 404：正文给的路径可能已被改名/移动（agent 常在产出后又改一次名）。
  // 让服务端在同目录里找真实文件，找到就下那个（页面上看到的仍是真实文件名），
  // 找不到才报错。
  const alt=url.replace('/m/file?','/m/file/resolve?');
  if(alt!==url){
   const r2=await fetch(alt,{method:'HEAD',cache:'no-store'});
   if(r2.ok){toast('原路径已失效，已找到同名文件');downloadAt(alt);return;}
  }
  toast('取不到这个文件（可能已移动或删除）');
 }catch(e){
  if(job.ctrl.signal.aborted){toast('已取消下载');dlSay('已取消下载');return;}
  if(job.phase==='get'){
   // 下到一半断了 / 长度对不上：不让用户白等，交给浏览器重下一次。
   // 4xx 例外——文件在下之前就没了，再去一次只会把 404 存成 file.txt。
   if(/^HTTP 4/.test((e&&e.message)||'')){
    toast('取不到这个文件（可能已移动或删除）');return;}
   dlStop(job);
   job.note='没下成，已改用浏览器下载';
   downloadAt(url);dlPhase(job,'handoff');dlSay(job.note);return;
  }
  toast('下载失败：网络不通');
 }finally{dlEnd(job);}
}
// Blob 下载没法再让服务端给名字：必须从 HEAD 的 Content-Disposition 里取，
// 不取就会存成「download」或随机名（下载契约的老坑）。
function cdName(headers){
 const cd=headers.get('content-disposition')||'';
 const star=/filename\*=UTF-8''([^;]+)/i.exec(cd);
 if(star){try{return decodeURIComponent(star[1]);}catch(_){}}
 const plain=/filename="([^"]*)"/i.exec(cd);
 return plain?plain[1]:'';
}
function dlSave(blob,name){
 const u=URL.createObjectURL(blob);
 const a=document.createElement('a');
 a.href=u;a.download=name;a.rel='noopener';
 document.body.append(a);a.click();a.remove();
 setTimeout(()=>URL.revokeObjectURL(u),60000);
}
function dlStop(job){job.xhrs.forEach(x=>{try{x.abort();}catch(e){}});}
// 一段字节流（range 为空＝整包）。进度事件按字节给，所以进度是连续的。
// 用 XHR 的 responseType='blob' 而不是 fetch 流：字节由网络栈直接写进 Blob，
// 不经 JS 手搬一遍——256MB 的文件手搬等于内存里同时放两份。
function dlPart(job,range){
 return new Promise((ok,no)=>{
  const x=new XMLHttpRequest();
  x.open('GET',job.url);x.responseType='blob';
  if(range)x.setRequestHeader('Range',range);
  job.xhrs.push(x);
  let prev=0;
  x.onprogress=e=>{if(e.loaded>prev){dlGot(job,e.loaded-prev);prev=e.loaded;}};
  const done=err=>{
   const i=job.xhrs.indexOf(x);if(i>=0)job.xhrs.splice(i,1);
   if(err)no(err);else ok(x.response);
  };
  x.onload=()=>done((x.status===200||x.status===206)&&x.response instanceof Blob
   ?null:new Error('HTTP '+x.status));
  x.onerror=()=>done(new Error('network'));
  x.onabort=()=>done(new Error('abort'));
  x.send();
 });
}
// 4 路并行：各下 1/4，拼成一个 Blob。任何一段失败就把其余几段掐掉，别让
// 后面的字节白跑。只用单段写法（服务端不支持多段 Range）。
async function dlParallel(job){
 const parts=4,size=Math.ceil(job.len/parts),bufs=new Array(parts);
 const one=i=>{
  const s=i*size,e=Math.min(s+size,job.len)-1;
  if(s>e){bufs[i]=new Blob([]);return Promise.resolve();}
  return dlPart(job,'bytes='+s+'-'+e).then(b=>{
   if(b.size!==e-s+1)throw new Error('size mismatch');
   bufs[i]=b;});
 };
 try{await Promise.all([one(0),one(1),one(2),one(3)]);}
 catch(e){dlStop(job);throw e;}
 // 类型显式带上：空段（new Blob([])）没有类型，混进去会让拼出来的 Blob 也变成无类型。
 return new Blob(bufs,{type:job.mime});
}
function dlEnd(job){
 job.live=false;
 // 「已保存」「已交给浏览器」多停一下，让人看清最后一帧。
 const wait=job.phase==='done'?1200:(job.phase==='handoff'?2400:0);
 setTimeout(()=>{
  if(DL.cur!==job)return;
  DL.cur=null;
  const next=DL.q.shift();
  if(next){dlStart(next);return;}
  dlHide(job);
 },wait);
}
function dlHide(job){
 clearTimeout(dlShowT);
 const h=$('dlHud');
 // 焦点还停在「取消」上：还给触发下载的那个文件行，别把焦点丢到 body。
 if(job&&job.el&&job.el.isConnected&&h.contains(document.activeElement))
  job.el.focus({preventScroll:true});
 h.classList.remove('on');
 document.body.classList.remove('dling');
 clearTimeout(dlHideT);
 dlHideT=setTimeout(()=>{if(!h.classList.contains('on'))h.hidden=true;},220);
}
function dlStart(job){
 DL.cur=job;
 dlPhase(job,'probe');
 clearTimeout(dlShowT);
 // 浮层已经亮着（上一个刚下完、还停在「已保存」）：直接换人，不用再等。
 dlShowT=setTimeout(()=>dlReveal(job,false),$('dlHud').hidden?DL_SHOW:0);
 dlRun(job);
}
// 下载统一入口（下载契约不变）：HEAD 探活 → 页面自己下（≤256MB，按字节报
// 进度）→ Blob 落盘；文件没了只 toast，不发起下载。el 是触发下载的那个文件行，
// 取消后把焦点还给它。同一个文件重复点不排两次队。
function saveFile(url,el){
 if(!url||url==='#')return;
 if((DL.cur&&DL.cur.url===url)||DL.q.some(j=>j.url===url)){
  toast('这个文件已经在下载了');return;}
 const job={url:url,el:el||null,name:dlGuessName(url),note:'',phase:'probe',
  live:true,shown:false,len:0,got:0,hist:[],paint:0,xhrs:[],mime:'',
  ctrl:new AbortController()};
 job.ctrl.signal.addEventListener('abort',()=>dlStop(job));
 // 排队的那一刻就重画：后面的进度事件最慢要 150ms 才来，「还有 N 个」不能等它。
 if(DL.cur){DL.q.push(job);if(DL.cur.shown)dlPaint(DL.cur);
  toast('已排队，前面还有 '+DL.q.length+' 个',1400);return;}
 dlStart(job);
}
$('dlCancel').onclick=()=>{
 const j=DL.cur;
 if(!j||!j.live)return;
 j.live=false;j.ctrl.abort();
};
// 产物行第二行原来放 rel 路径（「dist/AgentRMC-Setup.exe」）——上级目录对
// 认文件没用，名字里已经带得出（用户 2026-11-19）；换成修改时间，今天
// 只给时分、昨天/更早给日期，扫一眼就知道哪个是刚出炉的。
function fpTime(iso){
 const t=Date.parse(iso||'');if(isNaN(t))return '';
 const d=new Date(t),n=new Date();
 const hm=String(d.getHours()).padStart(2,'0')+':'+String(d.getMinutes()).padStart(2,'0');
 if(d.toDateString()===n.toDateString())return hm;
 n.setDate(n.getDate()-1);
 if(d.toDateString()===n.toDateString())return '昨天 '+hm;
 return (d.getMonth()+1)+'-'+String(d.getDate()).padStart(2,'0')+' '+hm;
}
function fpClose(){$('chatFilePanel').hidden=true;fpOpen=false;}
async function fpLoad(){
 const list=$('chatFileList');if(!list)return;
 list.replaceChildren();
 const ld=document.createElement('div');ld.className='fempty';
 ld.textContent='正在读产物与文件…';list.append(ld);
 try{
  const r=await fetch(fpUrl(''),{cache:'no-store'});
  if(r.status===401){showPair();return;}
  const j=await r.json();
  const files=(j&&j.files)||[];
  // 产物两类，混在一起按修改时间排，面板只展示「能下的东西」：
  // ① 工作区扫出来的（rel）；② 正文里提到的项目外产物（abs，桌面/别处）。
  // 以前只有 ①，agent 写到桌面的封面在面板里一条都看不到（用户 2026-11-21）。
  const arts=(j&&j.artifacts)||[];
  const mentioned=(j&&j.mentioned)||[];
  const prods=arts.concat(mentioned)
   .sort((a,b)=>((Date.parse(b.mtime||0)||0)-(Date.parse(a.mtime||0)||0)))
   .slice(0,30);
  list.replaceChildren();
  $('chatFileCount').textContent=
   ('产物 '+prods.length)+(files.length?(' · 文件 '+files.length):'');
  if(!prods.length&&!files.length){
   const e=document.createElement('div');e.className='fempty';
   e.textContent='还没有产物，也没有传上来的文件。';
   list.append(e);return;
  }
  // 产物行：图/文档/安装包，下载走工作区相对路径或项目外绝对路径。
  function fpRow(f){
   const a=document.createElement('a');a.className='mprow frow';
   a.href=fpUrl(null,f.rel,f.abs);a.download=f.name||'';
   a.onclick=e=>{e.preventDefault();saveFile(a.href,a);};
   const ic=document.createElement('span');ic.className='mpico';
   ic.innerHTML=FP_ICON;
   const wrap=document.createElement('span');wrap.className='mpname';
   const nm=document.createElement('b');nm.textContent=f.name||'';
   const dir=document.createElement('i');dir.className='fdir';
   dir.textContent=fpTime(f.mtime);
   wrap.append(nm,dir);
   const sz=document.createElement('span');sz.className='fsize';
   sz.textContent=attFmt(f.size||0);
   a.append(ic,wrap,sz);return a;
  }
  if(prods.length){
   const sec=document.createElement('div');sec.className='fpsec';
   sec.textContent='产物';list.append(sec);
   prods.forEach(f=>list.append(fpRow(f)));
  }
  // inbox 区在下：手机传上来的、电脑粘的图（粘图下载没意义，但留着）。
  if(files.length){
   const sec=document.createElement('div');sec.className='fpsec';
   sec.textContent='传到电脑的（inbox）';list.append(sec);
   files.forEach(f=>{
    const a=document.createElement('a');a.className='mprow frow';
    a.href=fpUrl(f.name);a.download=f.name||'';
    a.onclick=e=>{e.preventDefault();saveFile(a.href,a);};
    const ic=document.createElement('span');ic.className='mpico';
    ic.innerHTML=FP_ICON;
    const wrap=document.createElement('span');wrap.className='mpname';
    const nm=document.createElement('b');nm.textContent=f.name||'';
    const dir=document.createElement('i');dir.className='fdir';
    dir.textContent=fpTime(f.mtime);
    wrap.append(nm,dir);
    const sz=document.createElement('span');sz.className='fsize';
    sz.textContent=attFmt(f.size||0);
    a.append(ic,wrap,sz);list.append(a);
   });
  }
 }catch(e){
  list.replaceChildren();
  const er=document.createElement('div');er.className='fempty';
  er.textContent='连不上电脑';list.append(er);
 }
}
$('chatFiles').onclick=()=>{
 if(fpOpen){fpClose();return;}
 chatPanelsClose();
 fpOpen=true;
 $('chatFilePanel').hidden=false;
 fpLoad();
};
$('chatRefresh').onclick=()=>{
 if(!chatId)return;
 cNotice('','正在刷新记录…');
 chatMsgs=[];chatIds=new Set();chatTotal=0;chatHasMore=false;
 fetchTranscript(0,'init');
};
$('chatFileClose').onclick=fpClose;
function cGrow(p){
 const ta=$(p+'chatText');if(!ta)return;
 ta.style.height='auto';
 ta.style.height=Math.min(ta.scrollHeight,150)+'px';
}
function cValue(p,v){
 const ta=$(p+'chatText');if(!ta)return;
 ta.value=v;cGrow(p);cSync(p);
 if(p==='')draftTouch();
}
function cSync(p){
)HTML") + QString::fromUtf8(R"HTML( const ta=$(p+'chatText');if(!ta)return;
 cGrow(p);
 cNoticeDropOnEmpty(p);
 const n=ta.value.trim().length,cc=$(p+'chatChars');
 cc.hidden=n===0;
 if(n){cc.textContent=String(n);
  cc.className='cchars'+(n>C_MAX?' over':(n>C_MAX*0.8?' warn':''));}
 const b=$(p+'chatSend');
 if(b&&b.dataset.busy==='1')return;  // 在途：保持「派发中…」
 // 宿主报「这一轮正在跑」且输入框空着：这颗键让位给「停止生成」。
 if(cRunning()&&n===0&&!attHas(p)){cStopReady(p,!ta.disabled);return;}
 // 只有附件没有正文也能发（正文由路径自动拼）。
 cSendReady(p,!ta.disabled&&(n>0||attHas(p)));
}
// 这条会话此刻在不在跑：宿主插件每 5s 报一次 live（running 数组）。
// 两种入口都要判：从「派发页」进（chatKind='session'，startChat 就带了会话 id），
// 从「待我处理」卡片进（chatKind='work'，会话 id 要等 mergeChatPage 从载荷补）。
)HTML") + QString::fromUtf8(R"HTML(// 早先按 chatKind 分流过一次，结果工单面永远判不出 running——就是「停止没有」
// 的第二个原因。会话 id 一律以 chatSession 为准，没有就不判。
function chatSid(){return chatSession||'';}
function cRunning(){
 const sid=chatSid();
 if(!sid||!chatExe)return false;
 const live=((STATE||{}).dispatch||{}).live||{};
 let v=live[chatExe];
 if(!v){const want=String(chatExe).toLowerCase();
  for(const k in live){if(String(k).toLowerCase()===want){v=live[k];break;}}}
 return !!(v&&(v.running||[]).indexOf(sid)>=0);
}
function cStopReady(p,on){
 const b=$(p+'chatSend');if(!b)return;
 b.dataset.busy='0';b.disabled=!on;
 b.title='停止生成';b.setAttribute('aria-label','停止生成');
 if(b.classList)b.classList.add('stopmode');
 b.innerHTML=C_STOP_SVG;
}
function cSendReady(p,on){
 const b=$(p+'chatSend');if(!b)return;
 b.dataset.busy='0';b.disabled=!on;
 if(b.classList)b.classList.remove('stopmode');
 // 只留图标（用户 2026-11-18），文字退到 title/aria-label。
 b.title='派发';b.setAttribute('aria-label','派发');
 b.innerHTML=C_PLANE_SVG;
}
function cBusy(p){
 const b=$(p+'chatSend');if(!b)return;
 b.dataset.busy='1';b.disabled=true;b.innerHTML=C_SPIN_SVG;
}
// 解在途锁：只清标志，按钮状态交给下一次 cSync 按内容重算。手机这端
// postResult 是同步等 HTTP 回执的，失败/成功都必须自己复位，否则
// cSync 见 busy=1 会一直 return，按钮永远停在「派发中…」。
function cIdle(p){
 const b=$(p+'chatSend');if(b)b.dataset.busy='0';
}
function cNotice(p,text,kind){
 const bar=$(p+'chatBar'),el=$(p+'chatNotice');
 el.textContent=text||'';
 el.className='cnotice'+(kind?' '+kind:'');
 bar.hidden=!text;
}
// 输入清空 → 中性/成功类 notice 收起（"已派回，等回执…"这类不该在发下一发
// 之前一直占行）；失败类（bad）留着，草稿没了它还是唯一的拒绝原因可读。
function cNoticeDropOnEmpty(p){
 const bar=$(p+'chatBar');
 if(bar&&!bar.hidden&&!$(p+'chatNotice').classList.contains('bad')
    &&!$(p+'chatText').value.trim())bar.hidden=true;
}
function renderChatFrame(){
 // 返回键纯图标：这里只同步无障碍标签，别写 textContent（会把 SVG 冲掉）。
 $('chatBack').setAttribute('aria-label',chatKind==='session'?'返回派发':'返回待办');
 const title=chatMeta.sessionTitle||chatMeta.title||
  (chatKind==='session'?'会话 '+String(chatSession||'').slice(0,8):'会话');
 $('chatTitle').textContent=title;
 // 副标题只放跟大标题不重复的东西：待办页大标题往往就是宿主名/会话名，
 // 再写一遍 WorkBuddy.exe 加「共 N 条」是纯噪声——这里只留项目名。
 // 派发页多一个 Agent 名（大标题是会话标题，不会重复）。
 // 副标题两面同构：Agent 名 · 项目名（有谁放谁）。以前 work 面不报 Agent
 // 名，跟派发面的顶栏对不上（2026-11-19 用户指出）。
 const bits=[];
 const who=chatAgentName||chatMeta.agentName||'';
 if(who)bits.push(who);
 const proj=chatProject||chatMeta.project||'';
 if(proj)bits.push(projectName(proj));
 $('chatSub').textContent=bits.join(' · ');
 $('chatSub').hidden=!bits.length;
 $('chatText').placeholder=chatCanDispatch
  ?(chatKind==='session'?'写一句任务，派到这个会话…':'派回这条会话…')
  :'这个 Agent 暂不支持手机派发，记录只读';
 $('chatText').disabled=!chatCanDispatch;
 $('chatAttach').disabled=!chatCanDispatch;
 syncPermChip();
 if(dshChatReady())permEnsure();
 syncModelChip();
 mpRenderPanel();
 if(!chatCanDispatch)
  cNotice('','只读：该 Agent 的手机派发通道未开通；记录仍可查看。');
 if(chatKind!=='session'){
  const d=(STATE||{}).dispatch||{};
  const notice=(d.noticeId===chatId)?(d.notice||''):'';
  cNotice('',notice,d.noticeKind||'');
  if(d.draftId===chatId&&d.draftText&&!$('chatText').value)
   cValue('',d.draftText);
 }
 // 发送键只在有正文时点亮；派发未回执的在途态不接管。
 cSync('');
 // 失败原因也落到那张卡上（页顶 notice 在长记录里容易被滚出视野）。
 applyAnswerFailure();
}
// —— 模型选择（对齐 ZCode remote v4）：胶囊「选择模型 ⌄」/「模型名 档位 ⌄」；
// 一级面板＝‹ 上一步灰条（收起态隐藏）+ 供应商行（立方体图标+名+API 徽标，
// 选中 ✓ 否则 ›）+ 底部「管理模型」；二级＝「模型」分组标签 + 模型行（选中 ✓）
// + 思考强度滑杆（0＝跟随会话，1..5＝low/medium/high/xhigh/max）。
// 目录来自 STATE.dispatch.models（个人供应商清单，native 只读
// provider_config.json）；空目录 / 非 ZCode / 只读会话整块隐藏。
// 派发成功后选择一次性作废，胶囊回「选择模型」。
const MP_LVL_LABELS={off:'关',minimal:'极低',low:'极低',medium:'低',high:'中',xhigh:'极高',max:'最高',adaptive:'自适应'};
const MP_CUBE_SVG='<svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round"><path d="M12 2.5 20.5 7v10L12 21.5 3.5 17V7L12 2.5Z"/><path d="M3.5 7 12 11.7 20.5 7"/><path d="M12 11.7V21.5"/></svg>';
let mpOpen=false,mpLevel='providers',mpProvider=null;
let mpSel=null; // {providerId,modelId,level?}；null=不切换
function mpModels(){return ((STATE||{}).dispatch||{}).models||[];}
// 会话当前宿主：模型目录按它分流（与桌面端同款口径）——ZCode 读个人
// 供应商目录，OpenSquilla 读桥从网关 models.list 推来的 osqModels。
function mpExeNow(){
 return chatKind==='session'?chatExe:(chatMeta.agentExe||'');
}
function mpListFor(){
 const d=((STATE||{}).dispatch)||{};
 const e=mpExeNow();
 if(e==='OpenSquilla.exe')return d.osqModels||[];
 if(e==='DeepSeek Harness.exe')return d.dshModels||[];
 return d.models||[];
}
// 目录里某个模型的元数据（DSH 的 details：{name,efforts,defaultEffort}）。
function mpDetail(providerId,modelId){
 const list=mpListFor();
 for(const p of list){
  if(p&&p.providerId===providerId&&p.details)return p.details[modelId]||null;
 }
 return null;
}
function mpThoughts(){
 // 思考强度只有 ZCode 通道吃；OpenSquilla 档位值域不同且网关不校验
 //（实测瞎写也收），不给假答应——滑杆藏掉，一律跟随会话。
 if(mpExeNow()==='OpenSquilla.exe')return [];
 // DSH：档位由所选模型的适配器公布（每个模型不一样）；目录没带 details
 //（插件旧版）就不给滑杆，别拿固定五档瞎猜。
 if(mpExeNow()==='DeepSeek Harness.exe'){
  if(!mpSel)return [];
  const d=mpDetail(mpSel.providerId,mpSel.modelId);
  return d&&d.efforts&&d.efforts.length?d.efforts.map(e=>e.id):[];
 }
 return ((STATE||{}).dispatch||{}).thoughtLevels||
 ['low','medium','high','xhigh','max'];
}
function mpActive(){
 // 只要有会话就显示胶囊：用户要看的是「这条会话在用什么模型」，跟能不能在
 // 这里切模型是两件事。非 ZCode 时只报当前模型，不列可选。
 if(!chatCanDispatch)return false;
 return !!(chatKind==='session'?chatExe:chatMeta.agentExe);
}
// 有没有可切换的模型目录：ZCode 个人供应商 / OpenSquilla 网关目录（桥在线才有）/
// DSH 目录（插件读 ctx.llm 推来）。
function mpSwitchable(){
 if(mpListFor().length===0)return false;
 const e=mpExeNow();
 return e==='ZCode.exe'||e==='OpenSquilla.exe'||e==='DeepSeek Harness.exe';
}
// 这一家的切换是不是「会话级」（DSH 的模型本来就是会话级持久状态）。
function mpSessionLevel(){return mpExeNow()==='DeepSeek Harness.exe';}
function mpResetState(){mpOpen=false;mpLevel='providers';mpProvider=null;mpSel=null;}
function syncModelChip(){
 const chip=$('chatModelChip'),panel=$('chatModelPanel');
 const on=mpActive();
 chip.hidden=!on;
 if(!on){panel.hidden=true;return;}
 $('chatModelLabel').textContent=mpSel?mpSel.modelId:(chatModel||'选择模型');
 const lvl=$('chatModelLvl');
 lvl.hidden=!(mpSel&&mpSel.level);
 if(mpSel&&mpSel.level)lvl.textContent=MP_LVL_LABELS[mpSel.level]||mpSel.level;
 if(!mpOpen&&!panel.hidden)panel.hidden=true;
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
function mpRenderPanel(){
 const panel=$('chatModelPanel'),list=$('chatMpList'),
       back=$('chatMpBack'),foot=$('chatMpFoot'),
       thought=$('chatMpThought'),commit=$('chatMpCommit');
 if(!mpOpen||!mpActive()){panel.hidden=true;return;}
 panel.hidden=false;
 back.hidden=mpLevel==='providers'&&!mpProvider;
 list.replaceChildren();
 thought.hidden=true;
 commit.hidden=true;
 if(mpLevel==='providers'){
  foot.hidden=false;
   // 第一行是「会话自己当前的模型」：读到真实模型名就报出来，读不到才写
   // 「不切换」。选中态＝没做 override。
   const switchable=mpSwitchable();
   // 切得动就不挂整行说明（提示过重）；切不动才说明原因。
   foot.hidden=switchable;
   foot.textContent=switchable?'':'当前宿主不支持在 RMC 里切换模型';
  list.append(mpTextRow(chatModel?('会话当前 · '+chatModel):'会话当前（不切换）',!mpSel,()=>{
   mpSel=null;mpOpen=false;syncModelChip();panel.hidden=true;
  }));
  if(!switchable)return;
  mpListFor().forEach(p=>{
   list.append(mpSvgRow(MP_CUBE_SVG,p.name||p.providerId,
    mpExeNow()==='OpenSquilla.exe'?'网关':'API',
    mpSel&&mpSel.providerId===p.providerId,
    ()=>{mpProvider=p;mpLevel='models';mpRenderPanel();}));
  });
 }else{
  foot.hidden=true;
  const sec=document.createElement('div');sec.className='mpsec';
  sec.textContent='模型';
  list.append(sec);
  (mpProvider&&mpProvider.models||[]).forEach(mid=>{
   const d=mpProvider.details&&mpProvider.details[mid];
   list.append(mpTextRow(d&&d.name?d.name:mid,
    mpSel&&mpSel.providerId===mpProvider.providerId&&
    mpSel.modelId===mid,
    ()=>{
     // 档位随模型重算：不同模型公布的强度值域不一样，留着旧档会选出不存在的值。
     const prev=mpSel&&mpSel.level;
     mpSel={providerId:mpProvider.providerId,modelId:mid,level:null};
     const lv=mpThoughts();
     if(prev&&lv.indexOf(prev)>=0)mpSel.level=prev;
     else if(d&&d.defaultEffort&&lv.indexOf(d.defaultEffort)>=0)
      mpSel.level=d.defaultEffort;
     mpRenderPanel();syncModelChip();
    }));
  });
   // 思考强度：选中模型后出现，点选即切（不再拖滑杆 + 点提交键）
   if(mpSel){
    const lv=mpThoughts();
    if(lv.length){
     thought.hidden=false;
     const chips=$('chatMpChips');chips.replaceChildren();
     const d0=mpDetail(mpSel.providerId,mpSel.modelId);
     const nm={};((d0&&d0.efforts)||[]).forEach(e=>{nm[e.id]=e.name||e.id;});
     const mk=(label,val)=>{
      const b=document.createElement('button');b.type='button';
      b.className='mpchip'+(((mpSel.level||'')===val)?' on':'');
      b.textContent=label;
      b.onclick=()=>{
       if(((mpSel.level||'')===val))return;
       mpSel.level=val||null;
       mpCommitModel();  // 点强度 = 直接切
      };
      chips.append(b);
     };
     mk('默认','');
     lv.forEach(id=>mk(nm[id]||MP_LVL_LABELS[id]||id,id));
     $('chatMpTVal').textContent=mpSel.level
      ?(nm[mpSel.level]||MP_LVL_LABELS[mpSel.level]||mpSel.level):'默认';
    }
    // DSH 走会话级切换：点强度即生效；这颗键用于只换模型（不改强度）。
    const commit=$('chatMpCommit');
    commit.hidden=!mpSessionLevel();
   }
 }
}
$('chatModelChip').onclick=()=>{
 if(!mpActive())return;
 const was=mpOpen;
 chatPanelsClose();
 mpOpen=!was;
 if(mpOpen)mpRenderPanel();else $('chatModelPanel').hidden=true;
};
// 会话级切换（DSH）：立刻下发 switchModel，结果走 sendChat 之外的一条路
//（postResult 直接拿回执，不等 5 秒整窗）。
async function mpCommitModel(){
 if(!mpSel||!mpSessionLevel())return;
 const model={providerId:mpSel.providerId,modelId:mpSel.modelId,
  level:mpSel.level||''};
 mpOpen=false;$('chatModelPanel').hidden=true;
 const res=await postResult({cmd:'switchModel',exe:mpExeNow(),
  session:chatSession,providerId:model.providerId,modelId:model.modelId,
  level:model.level});
 mpResetState();syncModelChip();
 if(res.ok){
  // 成功只给一条短 toast（不再顶大横幅）；胶囊/记录会显示新模型。
  toast('已切换模型');
  load();fetchTranscript(0,'append');
 }else{
  cNotice('','没切成功：'+((res.data&&res.data.error)||('HTTP '+res.status)),'bad');
 }
}
$('chatMpCommit').onclick=mpCommitModel;
$('chatMpBack').onclick=()=>{mpLevel='providers';mpRenderPanel();};
function pickedModel(){
 if(!mpSel)return null;
 const model={providerId:mpSel.providerId,modelId:mpSel.modelId};
 if(mpSel.level)model.options={reasoningLevel:mpSel.level};
 return model;
}
// ---------- 手机聊天输入框：/ 命令与技能菜单 + 权限档位（DSH） ----------
// 数据走 hostTask：commands → commands.list(agent)；command → commands.execute；
// permission → permissionPresets.catalog()/current()/setPreset()。技能仍是
// skills.list(cwd)，勾选后 /名字 直接写进消息（DSH 的用法）。
let slashOpen=false,slashCmds=[],slashSkills=[],slashFor='',slashBusy=false,slashErr='',slashLoaded=false,slashPromise=null;
let permOpen=false,permOpts=[],permCur='',permFor='',permBusy=false,permLoaded=false;
)HTML") + QString::fromUtf8(R"HTML(let atOpen=false,atFiles=[],atSessions=[],atFor='',atBusy=false,atLoaded=false,atErr='',atSeq=0,atTimer=null;
function dshChatReady(){return chatExe==='DeepSeek Harness.exe'&&chatCanDispatch&&!!chatSid();}
// 输入框上方的几个上浮面板共用同一块位置：开一个就关掉其它。
function chatPanelsClose(){
 mpOpen=false;$('chatModelPanel').hidden=true;
 if(fpOpen)fpClose();
 slashOpen=false;$('chatSlashPanel').hidden=true;
 permOpen=false;$('chatPermPanel').hidden=true;
 atOpen=false;$('chatAtPanel').hidden=true;
}
function atReset(){
 atOpen=false;atFiles=[];atSessions=[];atFor='';atBusy=false;atLoaded=false;atErr='';atSeq++;
 if(atTimer){clearTimeout(atTimer);atTimer=null;}
 const p=$('chatAtPanel');if(p)p.hidden=true;
}
function slashReset(){
 slashOpen=false;slashCmds=[];slashSkills=[];slashFor='';slashBusy=false;slashErr='';slashLoaded=false;slashPromise=null;
 const p=$('chatSlashPanel');if(p)p.hidden=true;
}
function permReset(){
)HTML") + QString::fromUtf8(R"HTML( permOpen=false;permOpts=[];permCur='';permFor='';permBusy=false;permLoaded=false;
 const p=$('chatPermPanel');if(p)p.hidden=true;
}
function slashCtxKey(){return chatSid()+'|'+chatProjectPath();}
function slashQuery(){
 const v=(($('chatText')&&$('chatText').value)||'');
 if(v.charAt(0)!=='/')return '';
 const m=/^\/([^\s]*)$/.exec(v);
 return m?m[1].toLowerCase():'';
}
function slashMatches(name,desc,q){
 if(!q)return true;
 return (name+' '+(desc||'')).toLowerCase().indexOf(q)>=0;
}
function slashItems(){
 const q=slashQuery();
 // /goal 与 /plan 是最常用的两个，固定排在命令最前（用户 2027-01-02）；
 // 其余命令保持宿主给的顺序。
 const rank=n=>{const s=String(n||'');return s==='goal'?0:(s==='plan'?1:2);};
 const cmds=(slashCmds||[]).filter(c=>slashMatches(c.name,c.description,q));
 const pri=cmds.filter(c=>rank(c.name)<2).sort((a,b)=>rank(a.name)-rank(b.name));
 const rest=cmds.filter(c=>rank(c.name)>=2);
 return {
  q:q,
  cmds:pri.concat(rest),
  skills:(slashSkills||[]).filter(s=>s&&s.userInvocable!==false&&slashMatches(s.name,s.description,q)),
 };
}
function slashEnsure(force){
 if(!dshChatReady())return Promise.resolve();
 const key=slashCtxKey();
 if(!force&&slashLoaded&&slashFor===key)return Promise.resolve();
 if(slashPromise&&slashFor===key)return slashPromise;
 slashFor=key;slashBusy=true;slashErr='';slashCmds=[];slashSkills=[];slashLoaded=false;
 if(slashOpen)slashRender();
 const p=Promise.all([
  postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'commands',sessionId:chatSid()}),
  // 带 sessionId：让插件走宿主的会话技能目录（会话 cwd + 预设作用域），
  // 与 DSH 自己的 `/` 菜单同口径——只传 cwd 会漏掉 .agents/skills 里的技能。
  postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'skills',cwd:chatProjectPath(),sessionId:chatSid()})
 ]).then(([cr,sr])=>{
  if(slashFor!==key)return;
  slashBusy=false;slashLoaded=true;
  if(cr.ok&&cr.data&&cr.data.ok!==false)slashCmds=Array.isArray(cr.data.commands)?cr.data.commands:[];
  else slashErr='列不出斜杠命令（技能仍可用）：'+((cr.data&&cr.data.error)||('HTTP '+cr.status));
  if(sr.ok&&sr.data&&sr.data.pending)slashErr='技能清单正在列，稍后再打开';
  else if(sr.ok&&sr.data&&sr.data.ok!==false)slashSkills=Array.isArray(sr.data.skills)?sr.data.skills:[];
  if(slashOpen)slashRender();
 }).catch(e=>{
  slashBusy=false;slashLoaded=true;slashErr='列不出命令：'+errText(e);
  if(slashOpen)slashRender();
 });
 slashPromise=p;return p;
}
function slashHide(){slashOpen=false;$('chatSlashPanel').hidden=true;}
function slashPick(name){
 slashHide();
 cValue('','/'+name+' ');
 const ta=$('chatText');if(ta){try{ta.focus();}catch(e){}}
}
function slashRender(){
 if(!slashOpen)return;
 const panel=$('chatSlashPanel'),list=$('chatSlashList'),hint=$('chatSlashHint');
 if(!panel)return;
 panel.hidden=false;list.replaceChildren();hint.textContent='';
 if(slashBusy&&!slashLoaded){
  const d=document.createElement('div');d.className='dload';d.textContent='正在加载命令…';list.append(d);return;
 }
 const S=slashItems();
 if(slashErr){const n=document.createElement('div');n.className='shnote';n.textContent=slashErr;list.append(n);}
 const addSec=t=>{const s=document.createElement('div');s.className='fpsec';s.textContent=t;list.append(s);};
  const addRow=(name,desc,tag,isSkill)=>{
   const b=document.createElement('button');b.className='mprow oneline';
   const nm=document.createElement('span');nm.className='mpname';
   const bt=document.createElement('b');bt.textContent='/'+name;bt.style.fontWeight='600';nm.append(bt);
   if(tag){const s=document.createElement('span');s.className='badge';s.textContent=tag;nm.append(s);}
   if(desc){const d=document.createElement('span');d.className='mpdesc';d.textContent=desc;d.title=desc;nm.append(d);}
   const f=document.createElement('span');f.className='fwd';f.textContent=isSkill?'＋':'›';
   b.append(nm,f);b.onclick=()=>slashPick(name);list.append(b);
  };
 if(S.cmds.length){addSec('命令');S.cmds.forEach(c=>addRow(c.name,c.description+(c.hint?' · '+c.hint:''),'',false));}
 if(S.skills.length){addSec('技能');S.skills.forEach(s=>addRow(s.name,s.description||s.whenToUse||'',s.modelInvocable===false?'仅手动':'',true));}
 hint.textContent=slashBusy?'…':String(S.cmds.length+S.skills.length)+' 项';
 if(!S.cmds.length&&!S.skills.length&&!slashBusy){
  const e=document.createElement('div');e.className='fempty';
  e.textContent='没有匹配的命令或技能。输入 /名字 也能直接调用技能。';list.append(e);
 }
}
function slashOnInput(){
 if(!dshChatReady()){if(slashOpen)slashHide();return;}
 const v=($('chatText').value||'');
 if(v.charAt(0)==='/'){
  if(!slashOpen){chatPanelsClose();slashOpen=true;}
  slashEnsure();slashRender();
 }else if(slashOpen)slashHide();
}
$('chatCmdBtn').onclick=()=>{
 if(!dshChatReady())return;
 const was=slashOpen;chatPanelsClose();slashOpen=!was;
 if(slashOpen){slashEnsure();slashRender();}else $('chatSlashPanel').hidden=true;
};
$('chatSlashClose').onclick=()=>slashHide();
function syncPermChip(){
 const on=dshChatReady()&&permLoaded&&permOpts.length>0;
 $('chatPermChip').hidden=!on;
 $('chatTools').hidden=!dshChatReady();
 if(on){
  const o=permOpts.find(x=>x.value===permCur);
  $('chatPermName').textContent=o?(o.name||o.value):(permCur||'默认');
 }
}
function permEnsure(force){
 if(!dshChatReady())return;
 const key=chatSid();
 if(!force&&permLoaded&&permFor===key)return;
 if(permBusy&&permFor===key)return;
 permFor=key;permBusy=true;permLoaded=false;
 postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'permission',action:'get',sessionId:key})
 .then(res=>{
  if(permFor!==key)return;
  permBusy=false;permLoaded=true;
  if(res.ok&&res.data&&res.data.ok!==false){
   permOpts=Array.isArray(res.data.options)?res.data.options:[];
   permCur=String(res.data.current||'');
  }else permOpts=[];
  syncPermChip();
  if(permOpen)permRender();
 });
}
function permRender(){
 const panel=$('chatPermPanel'),list=$('chatPermList');
 if(!permOpen){panel.hidden=true;return;}
 panel.hidden=false;list.replaceChildren();
 if(permBusy&&!permLoaded){
  const d=document.createElement('div');d.className='dload';d.textContent='正在读权限档位…';list.append(d);return;
 }
 if(!permOpts.length){
  const e=document.createElement('div');e.className='fempty';
  e.textContent='这个 DSH 版本没有可选的权限档位。';list.append(e);return;
 }
 permOpts.forEach(o=>{
  const b=document.createElement('button');b.className='mprow';
  const nm=document.createElement('span');nm.className='mpname';
  const bt=document.createElement('b');bt.textContent=o.name||o.value;bt.style.fontWeight='600';nm.append(bt);
  if(o.description){const d=document.createElement('div');d.className='mpdesc';d.textContent=o.description;nm.append(d);}
  const ck=document.createElement('span');ck.className='check';ck.textContent=o.value===permCur?'✓':'';
  b.append(nm,ck);b.onclick=()=>permSet(o.value);list.append(b);
 });
}
async function permSet(value){
 if(permBusy||!dshChatReady())return;
 permBusy=true;
 const res=await postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'permission',action:'set',sessionId:chatSid(),preset:value});
 permBusy=false;permLoaded=true;
 if(res.ok&&res.data&&res.data.ok!==false){
  permCur=String(res.data.current||value);
  if(Array.isArray(res.data.options)&&res.data.options.length)permOpts=res.data.options;
  permOpen=false;$('chatPermPanel').hidden=true;
  syncPermChip();
  const o=permOpts.find(x=>x.value===permCur);
  cNotice('','权限已切到「'+(o?o.name||o.value:permCur)+'」','good');
  toast('已切权限');
 }else{
  cNotice('','权限没切成：'+((res.data&&res.data.error)||('HTTP '+res.status)),'bad');
  permRender();
 }
}
$('chatPermChip').onclick=()=>{
 if(!dshChatReady())return;
 const was=permOpen;chatPanelsClose();permOpen=!was;
 if(permOpen){permRender();permEnsure();}else $('chatPermPanel').hidden=true;
};
$('chatPermClose').onclick=()=>{permOpen=false;$('chatPermPanel').hidden=true;};
// ---------- 手机聊天输入框：@ 文件 / 会话上下文引用 ----------
// 数据走 hostTask kind=mentions：fileReferences.list(agent,query) 给相对路径候选，
// sessionReferenceResolver.remoteExportCandidates(agent,query) 给带 canonical
// mention 的会话候选。@[标题](dsh-session:<base64url>) 是 DSH 的规范写法——
// agent/pre-step 会解析它，并把被引用会话的快照作为上下文挂到这条消息后面。
function atTrigger(){
 const v=(($('chatText')&&$('chatText').value)||'');
 const m=/(^|\s)@([^\s"]*)$/.exec(v);
 return m?m[2]:null;
}
function atMentionForFile(path){
 const p=String(path||'');
 return '@'+(/\s/.test(p)?'"'+p+'"':p)+' ';
}
function atPick(text){
 const ta=$('chatText');const v=(ta&&ta.value)||'';
 const i=v.lastIndexOf('@');
 const pre=i>=0?v.slice(0,i):v;
 cValue('',pre+text);
 atHide();
 if(ta){try{ta.focus();}catch(e){}}
}
function atHide(){atOpen=false;$('chatAtPanel').hidden=true;}
function atEnsure(query){
 if(!dshChatReady())return;
 const seq=++atSeq;
 atBusy=true;atErr='';
 if(atOpen)atRender();
 postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'mentions',sessionId:chatSid(),query:query||''})
 .then(res=>{
  if(seq!==atSeq)return;
  atBusy=false;atLoaded=true;
  if(res.ok&&res.data&&res.data.ok!==false){
   atFiles=Array.isArray(res.data.files)?res.data.files:[];
   atSessions=Array.isArray(res.data.sessions)?res.data.sessions:[];
  }else{
   atFiles=[];atSessions=[];
   atErr='列不出引用候选：'+((res.data&&res.data.error)||('HTTP '+res.status));
  }
  if(atOpen)atRender();
 });
}
let atDebounce=null;
function atOnInput(){
 if(!dshChatReady()){if(atOpen)atHide();return;}
 const q=atTrigger();
 if(q===null){if(atOpen)atHide();return;}
 if(!atOpen){chatPanelsClose();atOpen=true;}
 atBusy=true;atRender();
 if(atDebounce)clearTimeout(atDebounce);
 atDebounce=setTimeout(()=>{atDebounce=null;atEnsure(atTrigger()||'');},140);
}
function atRender(){
 if(!atOpen)return;
 const panel=$('chatAtPanel'),list=$('chatAtList'),hint=$('chatAtHint');
 if(!panel)return;
 panel.hidden=false;list.replaceChildren();hint.textContent=atBusy?'…':'';
 if(atBusy&&!atFiles.length&&!atSessions.length){
  const d=document.createElement('div');d.className='dload';d.textContent='正在找文件与会话…';list.append(d);return;
 }
 if(atErr){const n=document.createElement('div');n.className='shnote';n.textContent=atErr;list.append(n);}
 const addSec=t=>{const s=document.createElement('div');s.className='fpsec';s.textContent=t;list.append(s);};
 if(atFiles.length){
  addSec('文件');
  atFiles.slice(0,30).forEach(f=>{
   const b=document.createElement('button');b.className='mprow';b.dataset.path=f.path;
   const nm=document.createElement('span');nm.className='mpname';
   const bt=document.createElement('b');bt.textContent=(f.kind==='directory'?'📁 ':'')+f.path;
   bt.style.fontWeight='600';bt.style.fontSize='13px';nm.append(bt);
   b.append(nm);b.onclick=()=>atPick(atMentionForFile(f.path));list.append(b);
  });
 }
 if(atSessions.length){
  addSec('会话');
  atSessions.slice(0,20).forEach(s=>{
   const b=document.createElement('button');b.className='mprow';b.dataset.session=s.sessionId;
   const nm=document.createElement('span');nm.className='mpname';
   const bt=document.createElement('b');bt.textContent='@'+(s.title||s.label||s.sessionId);
   bt.style.fontWeight='600';nm.append(bt);
   if(s.cwd){const d=document.createElement('div');d.className='mpdesc';d.textContent=s.cwd;nm.append(d);}
   b.append(nm);
   b.onclick=()=>atPick(s.mention?s.mention+' ':'@'+(s.title||s.label||'')+' ');
   list.append(b);
  });
 }
 if(!atFiles.length&&!atSessions.length&&!atBusy){
  const e=document.createElement('div');e.className='fempty';
  e.textContent='没有匹配的文件或会话。也可以直接输入 @相对路径 引用文件。';list.append(e);
 }
 hint.textContent=atBusy?'…':(atFiles.length+atSessions.length)+' 项';
}
$('chatAtBtn').onclick=()=>{
 if(!dshChatReady())return;
 const was=atOpen;chatPanelsClose();atOpen=!was;
 if(atOpen){atRender();atEnsure('');}else $('chatAtPanel').hidden=true;
};
$('chatAtClose').onclick=()=>atHide();
function mergeChatPage(p,mode){
 chatTotal=p.total||0; chatModel=p.model||chatModel; chatLive=p.live||null;
 // 会话的项目根以服务端为准：产物清单（messages[].files）就是按它解析的，链接、
 // 上传、电脑文件面板都用同一个根，两边不会各算各的（列表行的 project 只是
 // 进页面那一刻的初值）。
 if(chatKind==='session'&&p.project)chatProject=String(p.project);
 // 工单面（chatKind='work'）进来时只有工单 id：从载荷里补会话 id 与宿主 exe，
 // 否则「停止/插话」判不出这是哪条会话（两条路都要同一套 id）。
 if(!chatSession&&p.sessionId)chatSession=p.sessionId;
 if(!chatExe&&p.agentExe)chatExe=p.agentExe;
 if(!chatAgentName&&p.agentName)chatAgentName=p.agentName;
 const msgs=p.messages||[];
 if(mode==='init'){
  chatMsgs=msgs.slice();chatIds=new Set(chatMsgs.map(msgKey));
  paintChat('init');
 }else{
  const fresh=msgs.filter(m=>!chatIds.has(msgKey(m)));
  if(fresh.length){
   // 服务端已有 user 回声：撤掉本地先上屏的占位，别出现两条一样的。
   if(fresh.some(m=>m.role==='user'))chatMsgs=chatMsgs.filter(m=>!m._echo);
   fresh.forEach(m=>{chatIds.add(msgKey(m));chatMsgs.push(m);});
   paintChat('append');
  }
 }
 // 本地算剩余：轮询推的是最新页，它的 hasMore 不代表已加载范围之外还有旧页。
 chatHasMore=chatMsgs.length<chatTotal;
 renderChatFrame();
 renderLive();  // 没有新消息也要刷：本轮已跑时长在走
}
async function fetchTranscript(offset,mode){
 if(!chatId)return;
 const url=chatKind==='session'
  ?'/m/session?exe='+encodeURIComponent(chatExe)+'&session='
    +encodeURIComponent(chatSession)+'&offset='+offset+'&limit=50'
  :'/m/transcript?id='+encodeURIComponent(chatId)+'&offset='+offset+'&limit=50';
 try{
  const r=await fetch(url,{cache:'no-store'});
  if(r.status===401){showPair();return;}
  if(r.status===404){closeChat();return;}
  if(!r.ok)return;
  const p=await r.json();
  chatMeta=p;
  if(mode==='older'){
   chatLoading=false;chatTotal=p.total||chatTotal;
   const fresh=(p.messages||[]).filter(m=>!chatIds.has(msgKey(m)));
   if(fresh.length){
    const list=$('chatList');const prevH=list.scrollHeight,prevTop=list.scrollTop;
    fresh.forEach(m=>chatIds.add(msgKey(m)));
    chatMsgs=fresh.concat(chatMsgs);
    chatHasMore=chatMsgs.length<chatTotal;
    paintChat('prepend',prevH,prevTop);
   }else{const ld=$('chatLoad');if(ld)ld.textContent='上翻加载更早的记录';
    chatHasMore=chatMsgs.length<chatTotal;}
)HTML") + QString::fromUtf8(R"HTML(  }else{
   mergeChatPage(p,mode);
  }
 }catch(e){/* 网络抖一下，下一轮再试 */}
}
// 视图栈：手机的系统返回键/侧边手势在网页里就是 history.back()。单页应用
// 不压栈的话，它会直接把页面退掉回到浏览器主页（2026-11-19 用户反馈）。
// 这里只给「列表 → 会话聊天」压一层，返回键就变成「回到上一级」。
const VIEW_LIST='list', VIEW_CHAT='chat', VIEW_NEWTASK='newtask';
try{history.replaceState({v:VIEW_LIST},'');}catch(_){}
function pushChatView(){
 try{
  if(!(history.state&&history.state.v===VIEW_CHAT))history.pushState({v:VIEW_CHAT},'');
 }catch(_){}
}
function pushNewTaskView(){
 try{
  if(history.state&&history.state.v===VIEW_NEWTASK)history.replaceState({v:VIEW_NEWTASK},'');
  else history.pushState({v:VIEW_NEWTASK},'');
 }catch(_){}
}
window.addEventListener('popstate',e=>{
 const v=(e.state&&e.state.v)||VIEW_LIST;
)HTML") + QString::fromUtf8(R"HTML( // 新建任务面板：手机系统返回键 / 侧边返回手势会走到这里。栈里只压一层
 // （面板打开时压的 VIEW_NEWTASK）；在子页（预设 / 目录 / MCP…）返回时
 // 先按「上一步」退一级再重新压一层，才能连续侧滑一级级退，最后才关面板；
 // 不压栈会直接退出页面（2026-12-21 用户：新建任务没做侧滑返回适配）。
 if(ntOpen){
  if(ntView!=='form'){ntGoBack();pushNewTaskView();return;}
  ntCloseSheet();
  return;
 }
 // 栈已经回到 list，这里只负责关掉聊天页——**不要**再调 history.back()，
 // 否则会连退两级直接离开页面。
 if(v!==VIEW_CHAT&&chatId)closeChat();
});
function startChat(kind,id,meta){
 if(chatDraftKey)draftFlush();  // 切走前先把上一条会话的输入草稿落盘
 chatKind=kind;chatId=id;chatMsgs=[];chatIds=new Set();chatLoading=false;chatMeta={};chatLive=null;
 mpResetState();slashReset();permReset();atReset();
 chatExe=meta&&meta.exe||'';chatSession=meta&&meta.session||'';
 chatProject=meta&&meta.project||'';chatAgentName=meta&&meta.agentName||'';
 chatCanDispatch=meta&&meta.canDispatch!==false;
 chatDraftKey=chatDraftKeyOf(kind,id,meta);
 DRAFT_SUSPEND++;
 try{cValue('','');cNotice('','');attClear('');fpClose();}finally{DRAFT_SUSPEND--;}
 draftRestore();  // 回到这条会话：上次没发出去的文本/附件放回来
 pushChatView();
 render();fetchTranscript(0,'init');
}
function openChat(id){startChat('work',id,{});}
function openSession(agent,row){
 tab=1;
 startChat('session',row.id,{exe:agent.exe,session:row.id,project:row.project,
  agentName:agent.name,canDispatch:row.can_dispatch!==false});
}
function closeChat(){
 if(chatDraftKey)draftFlush();  // 退出会话：输入框文本与附件留作草稿，回来还在
 chatDraftKey='';
 DRAFT_SUSPEND++;
 try{cValue('','');attClear('');cNotice('','');}finally{DRAFT_SUSPEND--;}
 chatId='';chatMsgs=[];chatIds=new Set();chatModel='';chatLive=null;
 fpClose();
 chatKind='work';chatExe='';chatSession='';chatProject='';chatAgentName='';
 chatCanDispatch=true;
 slashReset();permReset();atReset();
 render();
 // 回来时顺手续一次会话目录：新建任务建的会话可能在进聊天页之后才落盘，
 // 别让派发页一直拿着进聊天前的那份旧列表。
 loadSessions(true);
}
async function sendChat(){
 const typed=$('chatText').value.trim();
 const refs=attText('');
 const t=typed?(refs?typed+'\n'+refs:typed):refs;
 if(!chatId||!chatCanDispatch)return;
 // 运行中：空输入＝停止（同桌面两端、同 DSH 自己的停止键）；有正文＝插话。
 if(cRunning()&&!t){
  cBusy('');
  const res=await postResult({cmd:'control',action:'stop',
   exe:chatExe,session:chatSession});
  cIdle('');cSync('');
  if(res.ok)cNotice('','已停止这一轮','good');
  else cNotice('','没停下来：'+((res.data&&res.data.error)||('HTTP '+res.status)),'bad');
  load();
  return;
 }
 if(!t)return;
 // DSH 的斜杠命令：只有 commands.list 里有的才走 commands.execute（/compact 这类
 // 不能当正文发给模型）；/技能名 不在命令表里，仍按原路写进消息。
 const cmdMatch=/^\/([^\s]+)(?:\s|$)/.exec(typed);
 if(cmdMatch&&chatKind==='session'&&chatExe==='DeepSeek Harness.exe'&&chatCanDispatch){
  if(!(slashLoaded&&slashFor===slashCtxKey()))await slashEnsure();
  if((slashCmds||[]).some(c=>c.name===cmdMatch[1])){
   cBusy('');
   cNotice('','正在执行 /'+cmdMatch[1]+'…');
   const res=await postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'command',
    sessionId:chatSid(),line:typed});
   cIdle('');
   const d=res.data||{};
   if(res.ok&&d.ok!==false&&d.executed!==false){
    const bad=d.resultKind==='error';
    cValue('','');attClear('');slashHide();atHide();
    cNotice('',(d.text||(bad?'/'+cmdMatch[1]+' 执行失败':'已执行 /'+cmdMatch[1])),bad?'bad':'good');
    toast(bad?'命令失败':'已执行 /'+cmdMatch[1]);
    load();fetchTranscript(0,'append');
   }else if(res.ok&&d.executed===false){
    cNotice('','这个 DSH 里没有 /'+cmdMatch[1]+' 这个命令（列表可能过期，刷新后再试）','bad');
   }else{
    cNotice('','命令没执行：'+(d.error||('HTTP '+res.status)),'bad');
   }
   return;
  }
 }
 if(cRunning()){
  cBusy('');
  const res=await postResult({cmd:'control',action:'steer',
   exe:chatExe,session:chatSession,text:t});
  cIdle('');
  if(!res.ok){
   // 插话没落地：正文留在框里（多半是这一轮刚好跑完了，直接再发就是新一轮）。
   cValue('',typed);
   cNotice('','没插进去：'+((res.data&&res.data.error)||('HTTP '+res.status))
    +'（草稿已保留）','bad');
   return;
  }
  cValue('','');attClear('');
  cNotice('','已插话：并进当前这一轮，不再另起一轮','good');
  toast('已插话');load();fetchTranscript(0,'append');
  return;
 }
 cBusy('');
 cNotice('','');  // 上一发的失败/提示文案清掉，别挂在这次发送上
 const model=pickedModel();
 // 先把这条消息画进对话（乐观回显），再等派发结果：人发出去立刻看得到。
 const echoId=chatEchoPush(t);
 cValue('','');  // 输入框先清掉；失败时把原文放回去
 const res=chatKind==='session'
  ?await postResult({cmd:'dispatchSession',agent:chatExe,session:chatSession,
     project:chatProject,text:t,model:model||undefined})
  :await postResult({cmd:'dispatch',id:chatId,text:t,model:model||undefined});
 if(!res.ok){
  // 失败：撤掉回显、正文放回框里改完可重发（cValue 会把高度/计数/按钮一起复位）；
  // 附件不清——路径还在 native 落盘目录里，直接再发一次即可。
  cIdle('');
  chatEchoDrop(echoId);
  cValue('',typed);
  const why=(res.data&&res.data.error)||('HTTP '+res.status);
  cNotice('','没发出去：'+why+'（草稿已保留）','bad');
  return;
 }
 cIdle('');
 cValue('','');attClear('');slashHide();atHide();
 // 派发成功：模型选择是一次性的，关掉面板并重置，下一发默认回「会话当前」。
 // 成功不再弹提示：气泡已经上屏，真记录回来后会替换本地占位。
 mpOpen=false;$('chatModelPanel').hidden=true;mpResetState();
 load();fetchTranscript(0,'append');
}
$('chatBack').onclick=()=>{
 // 栈里压着 chat 就让系统返回（和手势返回走同一条路），否则直接关。
 if(history.state&&history.state.v===VIEW_CHAT)history.back();
 else closeChat();
};
$('chatSend').onclick=sendChat;
$('chatAttach').onclick=()=>$('chatFile').click();
$('chatFile').onchange=()=>{
 // 先把 FileList 快照成数组再清 input.value——value 一清，FileList 当场变空。
 const files=Array.prototype.slice.call($('chatFile').files||[]);
 $('chatFile').value='';
 if(files.length)attUpload(files);
};
$('chatText').addEventListener('keydown',e=>{
 // 手机软键盘 enterkeyhint=send：Enter 直接发送；组合输入（拼音）中不发送。
 if(e.key==='Enter'&&!e.shiftKey&&!e.isComposing&&e.keyCode!==229){
  // @ 菜单开着且有候选：回车选第一条（把 @路径 / 会话 mention 写进消息），
  // 选完菜单收起，再按一次回车才是发送。
  if(atOpen){
   const f=atFiles[0],s=atSessions[0];
   if(f||s){e.preventDefault();
    if(f)atPick(atMentionForFile(f.path));else atPick((s.mention||'')+' ');return;}
  }
  // / 菜单开着：半截命令（没精确命中命令名）时回车选第一条；打全命令或带参数
  // （/compact、/compact 保留重点）则照常发送执行。
  if(slashOpen&&dshChatReady()){
   const m=/^\/([^\s]*)$/.exec($('chatText').value||'');
   if(m){
    const q=m[1].toLowerCase();
    const exact=q&&(slashCmds||[]).some(c=>c.name.toLowerCase()===q);
    if(!exact){
     const S=slashItems();
     const first=S.cmds.length?S.cmds[0].name:(S.skills.length?S.skills[0].name:null);
     if(first){e.preventDefault();slashPick(first);return;}
    }
   }
  }
  e.preventDefault();sendChat();}});
$('chatText').addEventListener('input',()=>{cSync('');draftTouch();slashOnInput();atOnInput();});
$('chatNew').onclick=()=>{const l=$('chatList');l.scrollTop=l.scrollHeight;
 chatAtBottom=true;$('chatNew').hidden=true;};
$('chatList').addEventListener('scroll',()=>{
 const list=$('chatList');
 chatAtBottom=list.scrollHeight-list.scrollTop-list.clientHeight<60;
 if(chatAtBottom)$('chatNew').hidden=true;
 if(list.scrollTop<80&&chatHasMore&&!chatLoading&&chatId){
  chatLoading=true;
  const ld=$('chatLoad');if(ld)ld.textContent='正在加载更早的记录…';
  fetchTranscript(chatMsgs.length,'older');
 }
});
// 阶段筛选胶囊：数量按当前全部未完结待办统计（切阶段时各档数量不互吞）。
const WORK_STAGE_DEFS=[['all','全部'],['needs-me','待处理'],['review','待验收'],['working','进行中']];
function renderStageBar(){
 const row=$('stageRow');if(!row)return;
 if(row.children.length!==WORK_STAGE_DEFS.length){
  row.replaceChildren();
  WORK_STAGE_DEFS.forEach(([key,label])=>{
   const b=document.createElement('button');
   b.type='button';b.className='wstage';b.dataset.stage=key;
   const t=document.createElement('span');t.textContent=label;
   const n=document.createElement('span');n.className='wn';
   b.append(t,n);
   b.onclick=()=>{
    if(workStage===key)return;
    workStage=key;
    // 切换筛选后把不可见的已勾项移出多选，避免误销隐藏卡片。
    const vis=new Set(sortedItems().map(i=>i.id));
    [...MULTI.sel].forEach(id=>{if(!vis.has(id))MULTI.sel.delete(id);});
    lastSig='';renderWork();
   };
   row.append(b);
  });
 }
 const all=openItems();
 WORK_STAGE_DEFS.forEach(([key],i)=>{
  const b=row.children[i];
  const n=key==='all'?all.length:all.filter(it=>it.stage===key).length;
  b.classList.toggle('on',workStage===key);
  b.setAttribute('aria-pressed',String(workStage===key));
  b.querySelector('.wn').textContent=String(n);
 });
 const ws=$('workSort');if(ws&&ws.value!==workSortMode)ws.value=workSortMode;
}
$('workSort').onchange=e=>{
 workSortMode=e.target.value||'priority';lastSig='';renderWork();
};
$('emptyReset').onclick=()=>{
 workStage='all';lastSig='';renderWork();
};
// 多选的所有视觉状态都原位同步：轮询/勾选不再 replaceChildren，滚动与按压不断。
function syncMultiUi(){
 const shown=sortedItems().filter(i=>!ACKED.has(i.id));
 const on=MULTI.on,count=MULTI.sel.size;
 $('multiSw').textContent=on?'完成':'多选';
 $('multiSw').classList.toggle('on',on);
 $('multiSw').setAttribute('aria-pressed',String(on));
 $('multiSw').disabled=!on&&shown.length===0;
 $('workHintText').textContent=on?'轻点卡片选择，再点一次取消':'左滑标为已处理 · 右滑回 Agent · 长按多选';
 $('workHint').hidden=shown.length===0;
 $('batchBar').hidden=!on;
 $('batchCount').textContent='已选 '+count+' 条';
 $('batchAck').disabled=!on||count===0;
 $('batchAll').disabled=shown.length===0;
 $('batchAll').textContent=(count>0&&count===shown.length)?'全不选':'全选';
 document.querySelectorAll('#list .card').forEach(c=>{
  const sel=MULTI.sel.has(c.dataset.id);
  c.classList.toggle('multi',on);c.classList.toggle('sel',on&&sel);
  c.setAttribute('role',on?'checkbox':'button');
  c.setAttribute('aria-checked',String(on&&sel));
  const title=c.querySelector('.name');
  c.setAttribute('aria-label',(title?title.textContent:'待办')+(on?(sel?'，已选':'，未选'):'，打开会话'));
  const chk=c.querySelector('.chk');if(chk)chk.classList.toggle('on',on&&sel);
 });
}
function setMulti(on,selectedId){
 MULTI.on=on;
 if(!on)MULTI.sel.clear();
 if(selectedId)MULTI.sel.add(selectedId);
 syncMultiUi();
}
$('multiSw').onclick=()=>{buzz(MULTI.on?6:12);setMulti(!MULTI.on);};
function toggleSel(id){
 if(MULTI.sel.has(id))MULTI.sel.delete(id);else MULTI.sel.add(id);
 buzz(6);syncMultiUi();
 const chk=document.querySelector('#list .card[data-id="'+CSS.escape(id)+'"] .chk');
 if(chk){chk.classList.remove('pop');void chk.offsetWidth;chk.classList.add('pop');}
}
// 左滑松手：从手指离开的位置继续滑出，不先跳回卡中；随后再收掉行高。
function ackOne(it,el){
 if(ACKED.has(it.id))return;
 ACKED.set(it.id,Date.now());buzz(8);
 const face=el&&el.querySelector('.face');
 if(face){el.classList.add('swiped');
  face.style.transition='transform .18s cubic-bezier(.4,0,1,1),opacity .18s ease';
  requestAnimationFrame(()=>{face.style.transform='translateX(-108%)';face.style.opacity='0';});}
 collapse(el);toast('已标记「'+shortTitle(it,12)+'」');
 setTimeout(()=>{act({cmd:'ack',id:it.id});},340);
}
$('batchAll').onclick=()=>{
 const items=sortedItems().filter(i=>!ACKED.has(i.id));
 if(MULTI.sel.size&&MULTI.sel.size===items.length)MULTI.sel.clear();
 else items.forEach(i=>MULTI.sel.add(i.id));
 buzz(6);syncMultiUi();
};
$('batchAck').onclick=()=>{
 const ids=[...MULTI.sel];
 if(!ids.length)return;
 const nodes=[...document.querySelectorAll('#list .card')];
 $('batchAck').disabled=true;$('batchAck').textContent='标记中…';
 // 逐条错开 45ms 收走，批量也有节奏；动画跑完再一次性发请求。
 ids.forEach((id,i)=>setTimeout(()=>{
  ACKED.set(id,Date.now());
  collapse(nodes.find(c=>c.dataset.id===id));
 },i*45));
 setTimeout(async()=>{
  let failed=0;
  for(const id of ids){if(!await post({cmd:'ack',id}))failed++;}
  setMulti(false);
  $('batchAck').disabled=false;$('batchAck').textContent='✓ 标为已处理';
  toast(failed?'已提交 '+(ids.length-failed)+' 条，'+failed+' 条待重试':'已标记 '+ids.length+' 条为已处理');
  load();
 },ids.length*45+380);
};
$('batchCancel').onclick=()=>setMulti(false);

function renderWork(){
 renderStageBar();
 // 手指还按着卡片时不做结构更新；下一轮轮询会再带上这份 state。
 if(ACTIVE_CARD)return;
 const items=sortedItems();
 // 已点销账但还没被 state 带走的条目先藏起来；请求失败（state 里还在）
 // 超过 5 秒就放回来，别让一次失败把卡片永久吞掉。
 const now=Date.now();
 const present=new Set(openItems().map(i=>i.id));
 ACKED.forEach((ts,id)=>{if(!present.has(id)||now-ts>5000)ACKED.delete(id);});
 const shown=items.filter(i=>!ACKED.has(i.id));
 const visible=new Set(shown.map(i=>i.id));
 MULTI.sel.forEach(id=>{if(!visible.has(id))MULTI.sel.delete(id);});
 // 多选和勾选不进入结构签名，它们由 syncMultiUi 原位处理。
 const sig=JSON.stringify(shown)+'|'+JSON.stringify((STATE||{}).dispatch||{})+
   '|'+[...ACKED.keys()].join(',')+'|stage:'+workStage+'|sort:'+workSortMode;
 const ae=document.activeElement;
 // 正在打字时不重排：2.5s 一轮的刷新不能把输入焦点冲掉。
)HTML") + QString::fromUtf8(R"HTML( if(ae&&(ae.tagName==='TEXTAREA'||ae.tagName==='INPUT'))return;
 if(sig===lastSig){syncMultiUi();return;}
 lastSig=sig;
 const list=$('list'),keep=list.scrollTop;
 list.replaceChildren();WHERE_HITS={};
 shown.forEach(it=>{const k=(it.title||'')+'|'+where(it);
  WHERE_HITS[k]=(WHERE_HITS[k]||0)+1;});
 shown.forEach(it=>list.append(card(it)));
 list.scrollTop=keep;
 const filtered=workStage!=='all';
 const emptyBox=$('empty');
 emptyBox.hidden=shown.length>0;list.hidden=shown.length===0;
 if(!shown.length){
  const h3=emptyBox.querySelector('h3'),p=emptyBox.querySelector('p');
  if(h3)h3.textContent=filtered?'当前筛选下没有待办':'没有需要你处理的事';
  if(p)p.innerHTML=filtered
    ?('「'+(WORK_STAGE_DEFS.find(d=>d[0]===workStage)||[])[1]+'」分类现在是空的，其它阶段可能还有事项。')
    :'Agent 等你确认、或任务做完时，这里会自动出现一条。<br>喊你靠电脑桌宠的语音；这一页开着时自动刷新。';
  $('emptyReset').hidden=!filtered;
 }
 syncMultiUi();
}
)HTML") + QString::fromUtf8(R"HTML(// ---------- 派发页：Agent 筛选 + 项目分组会话 + 点进聊天记录 ----------
async function loadSessions(force){
 if(catalogLoading)return;
 if(!force&&CATALOG&&Date.now()-catalogAt<15000){
  if(tab===1&&!chatId)renderDispatch();return;
 }
 catalogLoading=true;catalogError='';catalogAt=Date.now();
 if(tab===1&&!chatId)renderDispatch();
 try{
  const r=await fetch('/m/sessions',{cache:'no-store',
   signal:timeoutSignal(12000)});
  if(r.status===401){showPair();return;}
  if(!r.ok)throw new Error('HTTP '+r.status);
  CATALOG=await r.json();
  catalogAt=Date.now();dispatchSig='';
  const agents=CATALOG.agents||[];
  if(!agents.some(a=>a.exe===selectedExe))selectedExe=agents.length?agents[0].exe:'';
 }catch(e){
  catalogError='读不到会话目录：确认电脑上的 Agent 还开着，或点「刷新」重试。';
  toast(catalogError,2600);
 }finally{
  catalogLoading=false;
  if(tab===1&&!chatId)renderDispatch();
 }
}
// 横排圆形小图标：真实程序图标圆形裁剪（服务端 /m/agenticon），下垫短字标兜底。
// 普通态轻点只切换选中；移除/恢复统一进「编辑」模式（带 − / + 角标 + 撤销条，不弹 confirm）。
function agentShortLabel(name){
 const n=String(name||'');
 if(n==='DeepSeek Harness')return 'DeepSeek';
 if(n==='WorkBuddy AI')return 'Buddy AI';
 if(n==='WorkBuddy')return 'Buddy';
 return n||'Agent';
}
// 纯图标圆标：不放字母占位；服务端对 7 个候选都有真实/官方图标 PNG，万一加载失败也只换中性图形图标。
const AG_ICON_FALLBACK='data:image/svg+xml,'+encodeURIComponent('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#8a94a3" stroke-width="2"><rect x="4" y="4" width="7" height="7" rx="2"/><rect x="13" y="4" width="7" height="7" rx="2"/><rect x="4" y="13" width="7" height="7" rx="2"/><rect x="13" y="13" width="7" height="7" rx="2"/></svg>');
function buildAgentCircle(agent){
 const c=document.createElement('span');c.className='ag-circle';
 c.style.background='var(--w8)';
 const src=agent.icon||(agent.exe?('/m/agenticon?agent='+encodeURIComponent(agent.exe)): '');
 const im=document.createElement('img');im.className='ag-img';im.alt='';im.decoding='async';
 im.onerror=function(){if(im.dataset.fbk)return;im.dataset.fbk='1';im.src=AG_ICON_FALLBACK;};
 if(src)im.src=src;else im.src=AG_ICON_FALLBACK;
 c.append(im);
 return c;
}
function agentChip(agent){
 const b=document.createElement('button');
 b.type='button';
 b.className='ag-item'+(agent.exe===selectedExe?' on':'');
 b.dataset.exe=agent.exe;b.dataset.kind='active';
 b.setAttribute('aria-pressed',String(agent.exe===selectedExe));
 b.setAttribute('aria-label',(agent.name||agent.exe)+'，'+(agent.sessions||[]).length+' 个会话');
 b.title=agent.name||agent.exe;
 b.append(buildAgentCircle(agent));
 const nm=document.createElement('span');nm.className='ag-name';
 nm.textContent=agentShortLabel(agent.name||agent.exe);
 b.append(nm);
 if(AGENT_EDIT){
  const badge=document.createElement('span');badge.className='ag-badge rm';
  badge.setAttribute('aria-hidden','true');badge.textContent='−';
  b.append(badge);
 }
 b.onclick=(e)=>{
  e.preventDefault();
  if(AGENT_EDIT){hideDispatchAgent(agent);return;}
  if(selectedExe===agent.exe)return;
  selectedExe=agent.exe;dispatchSig='';
  $('sessList').scrollTop=0;renderDispatch();
 };
 return b;
}
function hiddenAgentChip(agent){
 const b=document.createElement('button');
 b.type='button';b.className='ag-item ag-hidden';
 b.dataset.exe=agent.exe;b.dataset.kind='hidden';
 b.setAttribute('aria-label','恢复 '+(agent.name||agent.exe));
 b.title='点按恢复「'+(agent.name||agent.exe)+'」到派发页';
 b.append(buildAgentCircle(agent));
 const nm=document.createElement('span');nm.className='ag-name';
 nm.textContent=agentShortLabel(agent.name||agent.exe);
 b.append(nm);
 const badge=document.createElement('span');badge.className='ag-badge add';
 badge.setAttribute('aria-hidden','true');badge.textContent='+';
 b.append(badge);
 b.onclick=(e)=>{e.preventDefault();restoreDispatchAgent(agent.exe,false);};
 return b;
}
function hideAgUndo(){
 if(agUndoTimer){clearTimeout(agUndoTimer);agUndoTimer=null;}
 agUndoFn=null;
 const bar=$('agUndoBar');if(bar)bar.hidden=true;
}
function showAgUndo(text,fn){
 hideAgUndo();
 $('agUndoTxt').textContent=text;agUndoFn=fn;
 const bar=$('agUndoBar');bar.hidden=false;
 agUndoTimer=setTimeout(hideAgUndo,5500);
}
async function hideDispatchAgent(agent){
 const exe=agent.exe;if(!exe||AGENT_PENDING.has(exe))return;
 AGENT_PENDING.add(exe);
 const nm=agent.name||exe;
 // 先乐观更新本地目录让圆图标立刻消失；失败回滚重拉。
 let removedObj=null;
 if(CATALOG&&Array.isArray(CATALOG.agents)){
  const i=CATALOG.agents.findIndex(a=>a.exe===exe);
  if(i>=0)removedObj=CATALOG.agents.splice(i,1)[0];
  if(removedObj){
   if(!Array.isArray(CATALOG.hidden_agents))CATALOG.hidden_agents=[];
   CATALOG.hidden_agents.push({exe:removedObj.exe,name:removedObj.name,icon:removedObj.icon});
  }
 }
 if(selectedExe===exe)selectedExe=CATALOG&&CATALOG.agents&&CATALOG.agents.length?CATALOG.agents[0].exe:'';
 dispatchSig='';renderDispatch();
 const res=await postResult({cmd:'agentHide',exe});
 AGENT_PENDING.delete(exe);
 if(res&&res.ok&&res.data&&res.data.ok){
  showAgUndo('已移除「'+nm+'」',()=>{restoreDispatchAgent(exe,true);});
  loadSessions(true);
 }else{
  toast((res&&res.data&&res.data.error)||'移除失败',2400);
  loadSessions(true);
 }
}
async function restoreDispatchAgent(exe,isUndo){
 if(!exe||AGENT_PENDING.has(exe))return;
 AGENT_PENDING.add(exe);
 if(isUndo)hideAgUndo();
 const res=await postResult({cmd:'agentRestore',exe});
 AGENT_PENDING.delete(exe);
 if(res&&res.ok&&res.data&&res.data.ok){
  if(!isUndo)toast('已恢复该 Agent');
  loadSessions(true);
 }else{
  toast((res&&res.data&&res.data.error)||'恢复失败',2400);
  loadSessions(true);
 }
}
function renderAgentStrip(agents){
 const chips=$('agentChips');chips.replaceChildren();
 agents.forEach(a=>chips.append(agentChip(a)));
 const hidden=(CATALOG&&CATALOG.hidden_agents)||[];
 if(AGENT_EDIT){
  if(hidden.length){
   const sep=document.createElement('span');sep.className='ag-sep';sep.setAttribute('aria-hidden','true');
   chips.append(sep);
   hidden.forEach(h=>chips.append(hiddenAgentChip(h)));
   if(hidden.length>1){
    const all=document.createElement('button');
    all.type='button';all.id='agRestoreAllBtn';all.className='ag-tool-btn';
    all.textContent='恢复全部';
    all.onclick=async()=>{
     const res=await postResult({cmd:'agentRestore'});
     if(res&&res.ok&&res.data&&res.data.ok){AGENT_EDIT=false;toast('已恢复全部 Agent');}
     else toast((res&&res.data&&res.data.error)||'恢复失败',2400);
     loadSessions(true);
    };
    chips.append(all);
   }
  }
 }
}
function syncAgentEditUi(activeCount,hiddenCount){
 const btn=$('agentEditBtn');
 btn.hidden=!CATALOG||(activeCount===0&&hiddenCount===0);
 btn.textContent=AGENT_EDIT?'完成':'编辑';
 btn.classList.toggle('on',AGENT_EDIT);
 btn.setAttribute('aria-pressed',String(AGENT_EDIT));
 $('sessList').style.pointerEvents=AGENT_EDIT?'none':'';
 $('sessList').style.opacity=AGENT_EDIT?'.45':'';
 if(AGENT_EDIT)$('dispatchCount').textContent='点 − 移除 · 右侧 + 恢复（可横滑查看）';
}
function sessionCard(agent,row){
 const el=document.createElement('div');el.className='sescard';
 if(row.can_dispatch===false)el.classList.add('readonly');
 el.tabIndex=0;el.setAttribute('role','button');
 el.setAttribute('aria-label',(row.title||'会话')+'，'+projectName(row.project)+
  '，'+agoText(row.updated_at));
 const main=document.createElement('div');main.className='sesmain';
 const top=document.createElement('div');top.className='sestop';
 const title=document.createElement('span');title.className='sestitle';
 title.textContent=row.title||('会话 '+String(row.id||'').slice(0,8));
 top.append(title);
 if(row.stage){
  const badge=document.createElement('span');badge.className='sesbadge';
  badge.textContent=LABEL[row.stage]||'待办';top.append(badge);
 }
 const meta=document.createElement('div');meta.className='sesmeta';
 const time=document.createElement('span');time.className='sestime';
 time.textContent='最近更新 · '+agoText(row.updated_at);
 meta.append(time);
 if(row.can_dispatch===false){
  const ro=document.createElement('span');ro.className='sesread';ro.textContent='只读';
  meta.append(ro);
 }
 main.append(top,meta);
 const arrow=document.createElement('span');arrow.className='searrow';arrow.textContent='›';
 el.append(main,arrow);
 const open=()=>{buzz(5);openSession(agent,row);};
 el.onclick=open;
 el.onkeydown=(e)=>{if(e.key==='Enter'||e.key===' '){e.preventDefault();open();}};
 return el;
}
function projectGroup(agent,label,rows,fullProject,archived,defaultOpen,stateKeyOverride,hideBadge){
 const groupKey=fullProject?projectKey(fullProject):'__ungrouped';
 const stateKey=stateKeyOverride||(agent.exe+'|'+groupKey);
 const group=document.createElement('div');group.className='projgroup';
 group.dataset.group=groupKey;
 if(archived)group.classList.add('archived');
 const head=document.createElement('button');head.className='projhead';
 const chev=document.createElement('span');chev.className='projchev';chev.textContent='›';
 const name=document.createElement('span');name.className='projlabel';name.textContent=label;
 head.append(chev,name);
 if(archived&&!hideBadge){
  const arc=document.createElement('span');arc.className='projarch';arc.textContent='已归档';
  head.append(arc);
 }
 const count=document.createElement('span');count.className='projcount';
 count.textContent=rows.length+' 个';
 head.append(count);
 head.title=fullProject||'没有项目路径的会话';
 const body=document.createElement('div');body.className='projbody';
 rows.forEach(row=>body.append(sessionCard(agent,row)));
 const stored=GROUP_STATE.get(stateKey);
 const open=stored===undefined?!!defaultOpen:stored;
 group.classList.toggle('closed',!open);
 body.hidden=!open;
 head.setAttribute('aria-expanded',String(open));
 head.setAttribute('aria-label',label+(archived?'，已归档':'')+'，'+rows.length+' 个会话，'+(open?'已展开':'已收起'));
 head.onclick=()=>{
  const opening=body.hidden;
  body.hidden=!opening;
  group.classList.toggle('closed',!opening);
  head.setAttribute('aria-expanded',String(opening));
  head.setAttribute('aria-label',label+(archived?'，已归档':'')+'，'+rows.length+' 个会话，'+(opening?'已展开':'已收起'));
  GROUP_STATE.set(stateKey,opening);
 };
 group.append(head,body);
 return group;
}
// 已归档单独成区（跟桌面同款）：整区默认收起，展开后内部仍按项目分组。
function archiveSection(agent,count,defaultOpen){
 const sec=document.createElement('div');sec.className='arcsec';
 const head=document.createElement('button');head.className='archead';
 const chev=document.createElement('span');chev.className='arcchev';chev.textContent='›';
 const name=document.createElement('span');name.className='arcname';name.textContent='已归档';
 const cnt=document.createElement('span');cnt.className='arccount';
 cnt.textContent=count+' 个会话';
 head.append(chev,name,cnt);
 head.title='已归档会话：项目目录已不存在，或宿主侧已归档。展开可查看记录。';
 const body=document.createElement('div');body.className='arcbody';
 const stateKey=agent.exe+'|__archive-section';
 const stored=GROUP_STATE.get(stateKey);
 const open=stored===undefined?!!defaultOpen:stored;
 const labelOf=opening=>'已归档，'+count+' 个会话，'+(opening?'已展开':'已收起');
 sec.classList.toggle('closed',!open);
 body.hidden=!open;
 head.setAttribute('aria-expanded',String(open));
 head.setAttribute('aria-label',labelOf(open));
 head.onclick=()=>{
  const opening=body.hidden;
  body.hidden=!opening;
  sec.classList.toggle('closed',!opening);
  head.setAttribute('aria-expanded',String(opening));
  head.setAttribute('aria-label',labelOf(opening));
  GROUP_STATE.set(stateKey,opening);
 };
 sec.append(head,body);
 return {el:sec,body};
}
function renderDispatch(){
 if(!CATALOG){
  renderAgentStrip([]);
  syncAgentEditUi(0,0);
  $('sessEmpty').hidden=true;
  $('sessList').hidden=false;
  const list=$('sessList');list.replaceChildren();
  if(catalogLoading){
   const d=document.createElement('div');d.className='dload';d.textContent='正在读取会话目录…';
   list.append(d);
  }else{
   const box=document.createElement('div');box.className='dempty';
   const h=document.createElement('h3');h.textContent='会话目录还没加载';
   const p=document.createElement('p');p.textContent=catalogError||'点右上角「刷新」读取最近会话。';
   box.append(h,p);list.append(box);
  }
  $('dispatchCount').textContent='先看上下文，再决定派给谁';
  syncNewTaskBtn();
  return;
 }
 const agents=CATALOG.agents||[];
 if(!agents.length){
  renderAgentStrip(agents);
  $('sessList').hidden=true;$('sessEmpty').hidden=false;
  $('dispatchCount').textContent='当前没有显示的 Agent';
  syncAgentEditUi(0,((CATALOG&&CATALOG.hidden_agents)||[]).length);
  syncNewTaskBtn();
  return;
 }
 if(!agents.some(a=>a.exe===selectedExe))selectedExe=agents[0].exe;
 const sig=selectedExe+'|'+(AGENT_EDIT?'e':'v')+'|'+JSON.stringify(CATALOG);
 if(sig===dispatchSig)return;
 dispatchSig=sig;
 renderAgentStrip(agents);
 const agent=agents.find(a=>a.exe===selectedExe)||agents[0];
 const rows=agent.sessions||[];
 const list=$('sessList');const keep=list.scrollTop;
 list.replaceChildren();list.hidden=false;$('sessEmpty').hidden=true;
 if(!rows.length){
  $('dispatchCount').textContent=agent.name+' · 暂无会话';
  list.hidden=true;$('sessEmpty').hidden=false;syncNewTaskBtn();
  syncAgentEditUi(agents.length,((CATALOG&&CATALOG.hidden_agents)||[]).length);return;
 }
const groups=new Map();
const unclassified=[];
rows.forEach(row=>{
)HTML") + QString::fromUtf8(R"HTML( // 没有项目，或项目是宿主自动生成的临时工作区（WorkBuddy 的日期目录等）：
 // 都是「单任务」，统一进未分类任务，不按目录名/日期各开一组。
 if(!hasProject(row.project)||row.generated){unclassified.push(row);return;}
 const key=projectKey(row.project);
 if(!groups.has(key))groups.set(key,{path:row.project,items:[]});
 groups.get(key).items.push(row);
});
)HTML") + QString::fromUtf8(R"HTML( const allGroups=[...groups.values()];
 const nameHits=new Map();
 allGroups.forEach(g=>{
)HTML") + QString::fromUtf8(R"HTML(  const n=base(g.path).toLowerCase();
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
 // （老路径、宿主归档）单独进「已归档」区，两边不混在一组里。
 const key=projectKey(g.path);
 const live=g.items.filter(r=>!r.archived);
 const dead=g.items.filter(r=>!!r.archived);
 if(live.length)active.push({key,label,items:live,fullProject:g.path});
 if(dead.length)archived.push({key,label,items:dead,fullProject:g.path});
});
const uncLive=unclassified.filter(r=>!r.archived);
const uncDead=unclassified.filter(r=>!!r.archived);
// 摘要只报活跃面：归档数量交给底部「已归档」区头。
// 未分类任务的条数不进摘要（用户 2026-11-19）：数字叠三个把行挤成
// 两行，组头本来也带数量，摘要里重复。
const liveCount=rows.filter(r=>!r.archived).length;
$('dispatchCount').textContent=agent.name+' · '+active.length+' 个项目'
 +' · '+liveCount+' 个活跃会话';
// 默认只展开最近的一个活跃项目，其余收起；项目再多也不会铺成一条长墙。
active.forEach((g,i)=>list.append(
 projectGroup(agent,g.label,g.items,g.fullProject,false,i===0)));
// 单任务会话统一收进一个「未分类任务」组，默认折叠。
if(uncLive.length)list.append(
 projectGroup(agent,'未分类任务',uncLive,'',false,false,agent.exe+'|__unclassified'));
 // 已归档收进底部独立分区：不跟活跃项目平铺，整区默认收起；
 // 展开后内部仍按项目分组，第一个默认展开。
const archTotal=archived.reduce((n,g)=>n+g.items.length,0)+uncDead.length;
if(archTotal){
 const box=archiveSection(agent,archTotal,false);
 archived.forEach((g,i)=>box.body.append(
  projectGroup(agent,g.label,g.items,g.fullProject,true,i===0,
   agent.exe+'|__archived|'+g.key,true)));
 if(uncDead.length)box.body.append(projectGroup(agent,'未分类任务',uncDead,'',true,false,
  agent.exe+'|__unclassified-archived',true));
 list.append(box.el);
}
 list.scrollTop=keep;
 syncAgentEditUi(agents.length,((CATALOG&&CATALOG.hidden_agents)||[]).length);
}
const AP_EDIT={source:'startmenu',sources:{},filter:'',loading:false,saving:false,confirm:null};
function apSetNote(text,bad){
 const el=$('apNote');if(!el)return;
 el.textContent=text||'';el.classList.toggle('bad',!!bad);el.hidden=!text;
}
function apSetCNote(text,bad){
 const el=$('apCNote');if(!el)return;
 el.textContent=text||'';el.classList.toggle('bad',!!bad);el.hidden=!text;
}
function apSetFieldError(id,msg){
 const el=$(id);if(!el)return;
 el.textContent=msg||'';el.hidden=!msg;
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
 const save=$('apSave');if(save)save.disabled=!ready;
 return ready;
}
function apSourceFolder(it){
)HTML") + QString::fromUtf8(R"HTML( if(it&&it.folder)return it.folder;
 return AP_EDIT.source==='desktop'?'桌面':'开始菜单';
}
function apSetCounts(){
 const cs=$('apCountStart');const cd=$('apCountDesk');
 const s=AP_EDIT.sources['startmenu'];const d=AP_EDIT.sources['desktop'];
 if(cs)cs.textContent=s?String((s.items||[]).length):'';
 if(cd)cd.textContent=d?String((d.items||[]).length):'';
}
function apUpdateFade(){
 const wrap=$('apSrcWrap');const list=$('apSrcList');if(!wrap||!list)return;
 const scrollable=list.scrollHeight>list.clientHeight+1;
 wrap.classList.toggle('can-scroll',scrollable);
 wrap.classList.toggle('at-end',!scrollable||
  list.scrollTop+list.clientHeight>=list.scrollHeight-2);
}
function apUpdatePicked(){
 const el=$('apPicked');if(!el)return;
 const path=(($('apPath')&&$('apPath').value)||'').trim();
 if(!path){el.textContent='';el.classList.remove('on');return;}
 const data=AP_EDIT.sources[AP_EDIT.source];
 const hit=((data&&data.items)||[]).find(it=>
  String(it.path||'').toLowerCase()===path.toLowerCase());
)HTML") + QString::fromUtf8(R"HTML( if(hit){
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
 document.querySelectorAll('#apSrcList .apitem').forEach(b=>{
  const match=!!curPath&&String(b.dataset.path||'').toLowerCase()===curPath;
  b.classList.toggle('on',match);
 });
}
function apSetSource(src){
 AP_EDIT.source=src;
 document.querySelectorAll('#apForm .aptab').forEach(b=>
  b.classList.toggle('on',b.dataset.src===src));
 const list=$('apSrcList');if(list)list.scrollTop=0;
 apLoadSource(src);
}
async function apLoadSource(src){
 apSetCounts();
 if(AP_EDIT.sources[src]){apRenderSources();return;}
 AP_EDIT.loading=true;apRenderSources();
 try{
  const res=await postResult({cmd:'appSources',source:src});
  const d=res&&res.data?res.data:null;
  if(d&&d.cmd==='appSources'&&d.ok) AP_EDIT.sources[src]=d;
  else AP_EDIT.sources[src]={items:[],error:(d&&d.error)||'读取失败'};
 }catch(e){AP_EDIT.sources[src]={items:[],error:'读取失败'};}
 AP_EDIT.loading=false;apRenderSources();
}
async function apPrefetchSource(src){
 if(AP_EDIT.sources[src])return;
 try{
  const res=await postResult({cmd:'appSources',source:src});
  const d=res&&res.data?res.data:null;
  if(d&&d.cmd==='appSources'&&d.ok&&!AP_EDIT.sources[src]) AP_EDIT.sources[src]=d;
 }catch(e){}
 apSetCounts();
 if(!$('apMask').hidden&&!$('apForm').hidden&&AP_EDIT.source===src&&AP_EDIT.sources[src])
  apRenderSources();
}
function apRenderSources(){
 const list=$('apSrcList');if(!list)return;
 const keep=list.scrollTop;
 const clearBtn=$('apFilterClear');
 if(clearBtn)clearBtn.hidden=!(AP_EDIT.filter||'').length;
 apSetCounts();
 list.replaceChildren();
 const data=AP_EDIT.sources[AP_EDIT.source];
 if(!data){
  const d=document.createElement('div');d.className='apsrcempty';
  d.textContent=AP_EDIT.loading?'正在读取…':'请选择来源目录';
  list.append(d);apUpdateFade();apUpdatePicked();return;
 }
 if(data.error&&!(data.items||[]).length){
  const d=document.createElement('div');d.className='apsrcempty';
  d.textContent=data.error;list.append(d);apUpdateFade();apUpdatePicked();return;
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
  const b=document.createElement('button');b.type='button';b.className='apitem';
  b.dataset.path=it.path||'';
  if(curPath&&String(it.path||'').toLowerCase()===curPath)b.classList.add('on');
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
  b.append(nm,tag,pt,sel);list.append(b);
 });
 list.scrollTop=keep;
 apUpdateFade();
 apUpdatePicked();
 setTimeout(apUpdateFade,0);
}
function apOpenForm(){
 const m=$('apMask');if(!m)return;
 AP_EDIT.source='startmenu';AP_EDIT.sources={};AP_EDIT.filter='';
 AP_EDIT.loading=false;AP_EDIT.saving=false;AP_EDIT.confirm=null;
 $('apForm').hidden=false;$('apConfirm').hidden=true;
 $('apSave').hidden=false;$('apConfirmBtn').hidden=true;
 $('apConfirmBtn').disabled=false;
 $('apTitle').textContent='添加应用';
 $('apName').value='';$('apPath').value='';$('apAlias').value='';
 $('apFilter').value='';
 const clearBtn=$('apFilterClear');if(clearBtn)clearBtn.hidden=true;
 document.querySelectorAll('#apForm .aptab').forEach(b=>
  b.classList.toggle('on',b.dataset.src==='startmenu'));
 apClearErrors();
 apSetCNote('',false);
 apValidate();
 apUpdatePicked();
 m.hidden=false;
 apLoadSource('startmenu');
 apPrefetchSource('desktop');
}
function apClose(){
 const m=$('apMask');if(m)m.hidden=true;
 AP_EDIT.confirm=null;
}
function apOpenConfirm(kind,row){
 const m=$('apMask');if(!m)return;
 AP_EDIT.confirm={kind:kind,row:row||null};
 $('apForm').hidden=true;$('apConfirm').hidden=false;
 $('apSave').hidden=true;$('apConfirmBtn').hidden=false;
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
  const hidden=((STATE||{}).apps||{}).hiddenApps||[];
  text='把所有被隐藏的内置应用重新显示到应用页'+
   (hidden.length?'（'+hidden.map(x=>x.name||x.id).join('、')+'）':'')+'？';
  label='恢复默认';
 }
 $('apTitle').textContent=title;
 $('apCText').textContent=text;
 $('apConfirmBtn').textContent=label;
 apSetCNote('',false);
 m.hidden=false;
}
async function apSaveForm(){
 const name=($('apName').value||'').trim();
 const path=($('apPath').value||'').trim();
 apClearErrors();
 if(!name)apSetFieldError('apNameErr','请填写名称');
 if(!path)apSetFieldError('apPathErr','请填写路径');
 if(!name||!path)return;
 if(AP_EDIT.saving)return;
 AP_EDIT.saving=true;
 apValidate();
 const aliases=($('apAlias').value||'').split(/[\s,，]+/).map(s=>s.trim()).filter(Boolean);
 apSetNote('正在保存…',false);
 const res=await postResult({cmd:'appAdd',name:name,path:path,aliases:aliases});
 AP_EDIT.saving=false;
 apValidate();
 const d=res&&res.data?res.data:null;
 if(res&&res.ok&&d&&d.ok){
  apClose();toast('已添加「'+(d.name||name)+'」');load();
 }else{
  const msg=(d&&d.error)||'保存失败';
  if(msg.includes('名字'))apSetFieldError('apNameErr',msg);
  else if(msg.includes('名称')&&msg.includes('路径')){
   if(!($('apName').value||'').trim())apSetFieldError('apNameErr','必填');
   if(!($('apPath').value||'').trim())apSetFieldError('apPathErr','必填');
  }else apSetNote(msg,true);
 }
}
async function apConfirmSubmit(){
 const c=AP_EDIT.confirm;if(!c)return;
 $('apConfirmBtn').disabled=true;apSetCNote('',false);
 let payload=null,okMsg='';
 if(c.kind==='remove'){
  payload={cmd:'appRemove',name:c.row.name,path:c.row.customPath};
  okMsg='已移除自定义应用';
 }else if(c.kind==='hide'){
  payload={cmd:'appHide',id:c.row.id};
  okMsg='已隐藏，可点「恢复默认」找回';
 }else{
  payload={cmd:'appRestore'};
  okMsg='已恢复默认';
 }
 const res=await postResult(payload);
 $('apConfirmBtn').disabled=false;
 const d=res&&res.data?res.data:null;
 if(res&&res.ok&&d&&d.ok){
  apClose();toast(okMsg);load();
 }else{
  apSetCNote((d&&d.error)||'操作失败',true);
 }
}
async function apRescan(){
 const res=await postResult({cmd:'appRescan'});
 AP_EDIT.sources={};
 apSetCounts();
 const d=res&&res.data?res.data:null;
 toast(res&&res.ok&&d&&d.ok?'已重新扫描':'重新扫描失败');
 load();
}
function apRenderEditButton(){
 const b=$('appsEdit');if(!b)return;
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
 const a=(STATE||{}).apps||{};
 const body=$('appsBody');if(!body)return;
 const hidden=a.hiddenApps||[];
 const rb=$('appsRestore');
 if(rb){
  rb.hidden=!hidden.length;
  rb.title=hidden.length?'恢复被隐藏的内置应用：'+
   hidden.map(x=>x.name||x.id).join('、'):'恢复被隐藏的内置应用';
 }
 apRenderEditButton();
 // 2.5s 一轮轮询：目录没变就不重建卡片，省得每次刷新都重置点击与滚动；
 // 编辑态切换时强制重建（普通态不渲染任何删除元素）。
 const sig=JSON.stringify(a)+'|'+APPS_EDITING;
 if(sig===appsSig)return;
 appsSig=sig;
 const keep=body.scrollTop;
 body.replaceChildren();
 const grid=document.createElement('div');grid.id='appsGrid';
 const rows=a.rows||[];
 rows.forEach(r=>{
  const card=document.createElement('div');
  card.className='appcard'+(r.found?' on':'')+(APPS_EDITING?' editing':'');
  const ico=document.createElement('div');ico.className='aico';
  if(r.icon){const im=document.createElement('img');im.src=r.icon;im.alt='';im.decoding='async';ico.append(im);}
  // 图标 + 应用名：名字要留，否则一排图标认不出谁是谁（用户 2026-11-25）。
  // 默认来源不画；非默认态（网址/没装）给个小徽标。
  const n=document.createElement('span');n.className='aname';n.textContent=r.name||'';
  card.append(ico,n);
  const stateText=String(r.state||'');
  if(stateText){
   const s=document.createElement('span');
   const accent=(stateText==='自定义'||stateText==='网址');
   s.className='abadge'+(r.found?'':' miss')+(accent?' accent':'');
   s.textContent=stateText;
   card.append(s);
  }
  if(APPS_EDITING){
   const del=document.createElement('button');
   del.className='adel';del.type='button';del.textContent='×';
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
   card.onclick=()=>{toast('正在打开 '+(r.name||'')+'…');
    act({cmd:'appOpen',id:r.id});};
  }else if(APPS_EDITING){
   card.title='编辑模式：点右上角 × '+(r.custom?'移除自定义应用':'隐藏内置应用');
  }else{
   card.title=r.stateTip||'没装';
  }
  grid.append(card);
 });
 body.append(grid);
 body.scrollTop=keep;
}
// 多选批量销账 + 左滑销账的暂存：MULTI.sel 存待办 id，ACKED 是刚点过销账、
// 等 state 追认的那些（下一轮刷新前先别让它们回来）。
const MULTI={on:false,sel:new Set()};
// 已点「标为已处理」的 id → 时间戳。乐观更新：先把卡片收走，等下一轮 state 追认；
// 追认不到（请求失败）5 秒后放回来。
const ACKED=new Map();

// ---------- 新建任务（DSH，2026-12-20；参考 dsh-go 做法）----------
// 目录 / 预设 / MCP / 技能清单来自插件推的 STATE.dispatch.dshTask（hostTaskCatalog）：
//   - 目录：宿主的目录选择器（hostTask kind=browse）逐级浏览 + 工作区快捷项；
//   - 预设：catalog.presets（创建时带给 sessionController.create）；
//   - MCP：主机级开关（hostTask kind=mcp action=enable|disable/probe）——开关对
//     DSH 里所有会话生效，不是只对这条新会话；
//   - 技能：按所选目录列（hostTask kind=skills cwd），勾选的会以 `/名字` 前缀
//     写进首条消息——DSH 的用法就是把技能名写在消息里（没有单独的启停）。
// 提交走 hostTask kind=create：插件在进程内建会话（不碰 DSH 窗口和前台焦点），
// 可选切模型、发首条消息。回执到了刷新会话列表。
let ntOpen=false,ntView='form',ntBusy=false;
let ntCwd='',ntPreset='',ntSkills=[],ntModel=null;
let ntBrowsePath='',ntBrowseData=null,ntBrowseLoading=false,ntDrives=[];
let ntBrowseStack=[];  // 浏览过的目录层：[{path,data,loading}]，最后一个是当前
let ntSkillsData=null,ntSkillsLoading=false,ntSkillsErr='',ntSkillsSeq=0;
let ntMcpLocal={};   // 开关后的本地覆盖（catalog 重推前先反映出来）
function ntCat(){
 const d=(STATE||{}).dispatch||{};
 return d.dshTask||{};
}
function ntCaps(){return ntCat().capabilities||{};}
// 盘符根：目录清单（catalog.drives）随 state 推来，一进「目录」第一屏就能切盘；
// 已经 browse 过的话，listing.drives 是更新鲜的读数。
function ntDriveList(){
 const c=(ntCat().drives||[]).filter(Boolean);
 if(c.length)return c;
 return (ntDrives||[]).filter(Boolean);
}
function ntAgentExe(){
 // 派发页当前选中的宿主；新建任务只对 DSH 开放。
 return selectedExe||'';
}
function syncNewTaskBtn(){
 const b=$('sessNew');if(!b)return;
 const c=ntCat();
 const on=ntAgentExe()==='DeepSeek Harness.exe'&&!!(c.capabilities&&c.capabilities.create);
 b.hidden=!on;
}
function ntCloseSheet(){
 ntOpen=false;ntView='form';ntBusy=false;
 $('ntSheet').hidden=true;
}
// 「关闭」：面板自己压的那层历史也要一起退掉，否则下一记返回键会先撞上它。
function ntDismiss(){
 ntCloseSheet();
 if(history.state&&history.state.v===VIEW_NEWTASK){
  try{history.back();}catch(_){}
 }
}
function ntOpenSheet(){
 const c=ntCat();
 if(!c.capabilities||!c.capabilities.create){
)HTML") + QString::fromUtf8(R"HTML(  toast('DSH 插件没推来新建任务目录（确认插件是新版、DSH 开着）');return;
 }
 ntOpen=true;ntView='form';ntBusy=false;
  ntSkills=[];ntModel=null;ntMcpLocal={};ntSkillsData=null;ntSkillsErr='';ntSkillsSeq++;ntDraft='';
  ntDrives=(c.drives||[]).filter(Boolean);
  ntBrowseStack=[];ntBrowseData=null;ntBrowseLoading=false;ntBrowsePath='';
 const presets=c.presets||[];
 let defPreset='';
 for(const p of presets){if(p.isDefault){defPreset=p.id;break;}}
 if(!defPreset&&presets.length)defPreset=presets[0].id;
 ntPreset=defPreset||'';
 const ws=c.workspaces||[];
 ntCwd=ntCwd&&ws.some(w=>w.path===ntCwd)?ntCwd:(ws.length?ws[0].path:'');
  $('ntSheet').hidden=false;
  pushNewTaskView();
  ntRender();
}
function ntPresetName(id){
 for(const p of (ntCat().presets||[])){if(p.id===id)return p.name||p.id;}
 return id||'默认';
}
function ntRender(){
 if(!ntOpen)return;
 const body=$('ntBody'),foot=$('ntFoot'),title=$('ntTitle'),back=$('ntBack');
 body.replaceChildren();foot.replaceChildren();
 foot.hidden=true;
 const view=ntView;
 const presetRow=v=>{
)HTML") + QString::fromUtf8(R"HTML(  const r=document.createElement('button');r.className='shrow';
  const k=document.createElement('span');k.className='k';k.textContent='预设';
  const val=document.createElement('span');val.className='v'+(v?'':' dim');
  val.textContent=v||'默认';
  const f=document.createElement('span');f.className='fwd';f.textContent='›';
  r.append(k,val,f);
  return r;
 };
 const note=text=>{const n=document.createElement('div');n.className='shnote';n.textContent=text;body.append(n);};
 if(view==='form'){
  title.textContent='新建任务';
  back.hidden=true;
  // 目录
  const rDir=document.createElement('button');rDir.className='shrow';
  const k1=document.createElement('span');k1.className='k';k1.textContent='目录';
  const v1=document.createElement('span');v1.className='v'+(ntCwd?'':' dim');
  v1.textContent=ntCwd||'选择工作目录';
  if(ntCwd){v1.title=ntCwd;v1.style.whiteSpace='normal';v1.style.wordBreak='break-all';}
  const f1=document.createElement('span');f1.className='fwd';f1.textContent='›';
  rDir.append(k1,v1,f1);
  rDir.onclick=()=>{ntBrowseStack=[];ntView='browse';ntBrowsePath=ntCwd;ntBrowseData=null;
   ntBrowseLoading=false;ntRender();};
  body.append(rDir);
  // 预设（有预设清单才显示）
  if((ntCat().presets||[]).length){
   const rPre=presetRow(ntPresetName(ntPreset));
   rPre.onclick=()=>{ntView='preset';ntRender();};
   body.append(rPre);
  }
  // 模型（有 DSH 模型目录才显示）
  if((((STATE||{}).dispatch||{}).dshModels||[]).length){
   const rM=document.createElement('button');rM.className='shrow';
   const k=document.createElement('span');k.className='k';k.textContent='模型';
   const val=document.createElement('span');val.className='v'+(ntModel?'':' dim');
   val.textContent=ntModel?(ntModelName(ntModel)+(ntModel.level?' · '+(MP_LVL_LABELS[ntModel.level]||ntModel.level):'')):'会话默认';
   const f=document.createElement('span');f.className='fwd';f.textContent='›';
   rM.append(k,val,f);
   rM.onclick=()=>{ntView='model';ntRender();};
   body.append(rM);
  }
  // MCP
  if(ntCaps().mcpToggle){
   const list=ntCat().mcp||[];
   const rMcp=document.createElement('button');rMcp.className='shrow';
   const k=document.createElement('span');k.className='k';k.textContent='MCP';
   const val=document.createElement('span');val.className='v';
   const on=list.filter(s=>ntMcpState(s)!=='disabled').length;
   val.textContent=list.length?('已开 '+on+' / 共 '+list.length+' · 主机级'):'没有配置 MCP';
   const f=document.createElement('span');f.className='fwd';f.textContent='›';
   rMcp.append(k,val,f);
   rMcp.onclick=()=>{ntView='mcp';ntRender();};
   body.append(rMcp);
  }
  // 技能
  if(ntCaps().skills){
   const rSk=document.createElement('button');rSk.className='shrow';
   const k=document.createElement('span');k.className='k';k.textContent='技能';
   const val=document.createElement('span');val.className='v'+(ntSkills.length?'':' dim');
   val.textContent=ntSkills.length?ntSkills.map(n=>'/'+n).join(' '):'按目录列，可勾选（写进首条消息）';
   const f=document.createElement('span');f.className='fwd';f.textContent='›';
   rSk.append(k,val,f);
   rSk.onclick=()=>{
    if(!ntCwd){toast('先选目录，再列技能');return;}
    ntView='skills';ntRender();
    if(!ntSkillsData)ntLoadSkills();
   };
   body.append(rSk);
  }
  // 首条消息
  const ta=document.createElement('textarea');ta.className='shtext';
  ta.id='ntText';ta.placeholder='写一句任务…（可以留空：只建会话）';
  ta.value=ntDraft;
  ta.oninput=()=>{ntDraft=ta.value;ntSyncSubmit();};
  body.append(ta);
  if(ntSkills.length)note('勾选的技能会以 /名字 写在首条消息开头。');
  // 底部按钮
  const bGo=document.createElement('button');bGo.className='shbtn primary';bGo.id='ntCreate';
  bGo.textContent=ntBusy?'正在新建…':'新建任务';
  bGo.disabled=ntBusy||!ntCwd;
  bGo.onclick=()=>ntSubmit();
  foot.append(bGo);foot.hidden=false;
 }else if(view==='preset'){
  title.textContent='选择预设；未开始跑之前可换';back.hidden=false;
  const cur=ntCat().presets||[];
  cur.forEach(p=>{
   const r=document.createElement('button');r.className='shrow';
   const k=document.createElement('span');k.className='k';k.textContent=p.isDefault?'默认':'';
   const v=document.createElement('span');v.className='v';
   v.textContent=p.name||p.id;
   if(p.description){const sub=document.createElement('div');sub.className='sub';sub.textContent=p.description;v.append(sub);}
   const ck=document.createElement('span');ck.className='chk';ck.textContent=p.id===ntPreset?'✓':'';
   r.append(k,v,ck);
   r.onclick=()=>{
    // 预设不同挂的技能提供者/排布不同：换预设后技能清单与已选技能一起作废。
    if(ntPreset!==p.id){ntPreset=p.id;ntSkills=[];ntSkillsData=null;ntSkillsErr='';ntSkillsSeq++;}
    ntView='form';ntRender();
   };
   body.append(r);
  });
 }else if(view==='model'){
  title.textContent='模型（可留空跟随会话默认）';back.hidden=false;
  const no=document.createElement('button');no.className='shrow';
  const nv=document.createElement('span');nv.className='v';nv.textContent='不指定';
  const nc=document.createElement('span');nc.className='chk';nc.textContent=ntModel?'':'✓';
  no.append(nv,nc);no.onclick=()=>{ntModel=null;ntView='form';ntRender();};body.append(no);
  const models=((STATE||{}).dispatch||{}).dshModels||[];
  for(const prov of models){
   const sec=document.createElement('div');sec.className='mpsec';sec.textContent=prov.name||prov.providerId;
   body.append(sec);
   for(const mid of (prov.models||[])){
    const d=(prov.details||{})[mid]||{};
    const r=document.createElement('button');r.className='shrow';
    const v=document.createElement('span');v.className='v';v.textContent=d.name||mid;
    const on=ntModel&&ntModel.providerId===prov.providerId&&ntModel.modelId===mid;
    const ck=document.createElement('span');ck.className='chk';ck.textContent=on?'✓':'';
    r.append(v,ck);
    r.onclick=()=>{
     // 档位随模型重算：不同模型公布的强度值域不一样；没选过档时用该模型
     // 公布的默认档（与聊天页模型面板同一口径）。
     const efforts=((d.efforts)||[]).map(e=>e.id);
     const prev=ntModel&&ntModel.providerId===prov.providerId?ntModel.level:'';
     let level='';
     if(prev&&efforts.indexOf(prev)>=0)level=prev;
     else if(d.defaultEffort&&efforts.indexOf(d.defaultEffort)>=0)level=d.defaultEffort;
     ntModel={providerId:prov.providerId,modelId:mid,level:level};
     ntView='form';ntRender();
    };
    body.append(r);
   }
  }
  if(ntModel){
   const efforts=(ntModelEfforts());
   if(efforts.length){
    const sec=document.createElement('div');sec.className='mpsec';sec.textContent='思考强度';
    body.append(sec);
    const chips=document.createElement('div');chips.className='shchips';
    const mk=(label,val,on)=>{const b=document.createElement('button');b.className='shchip'+(on?' on':'');
     b.textContent=label;b.onclick=()=>{ntModel.level=val;ntRender();};chips.append(b);};
    mk('默认','',!ntModel.level);
    efforts.forEach(e=>mk(e.name||e.id,e.id,ntModel.level===e.id));
    body.append(chips);
   }
  }
 }else if(view==='mcp'){
  title.textContent='MCP 服务器（主机级：开关对所有会话生效）';back.hidden=false;
  const list=ntCat().mcp||[];
  if(!list.length){const e=document.createElement('div');e.className='dempty';
   const p=document.createElement('p');p.textContent='这个 DSH 里没有配置 MCP 服务器。';e.append(p);body.append(e);}
  list.forEach(s=>{
   const state=ntMcpState(s);
   const r=document.createElement('div');r.className='shrow';
   const left=document.createElement('div');left.style.flex='1';left.style.minWidth='0';
   const nm=document.createElement('div');nm.className='v';nm.textContent=s.name;
   const sub=document.createElement('div');sub.className='sub';
   const stt=document.createElement('span');stt.className='stt'+(state==='connected'?' on':(state==='failed'?' bad':''));
   stt.textContent=state==='connected'?('已连接'+(s.toolCount?' · '+s.toolCount+' 工具':'')):
    (state==='disabled'?'已停用':(state==='failed'?'失败'+(s.error?'：'+s.error:''):state));
   sub.append(stt);
   left.append(nm,sub);r.append(left);
   if(ntCaps().mcpToggle&&s.toggleable!==false){
    const tg=document.createElement('button');tg.className='shx';
    tg.textContent=state==='disabled'?'开启':'停用';
    tg.onclick=()=>ntMcpAction(s.name,state==='disabled'?'enable':'disable',tg);
    r.append(tg);
   }
   if(ntCaps().mcpProbe){
    const pr=document.createElement('button');pr.className='shx';pr.textContent='测试';
    pr.onclick=()=>ntMcpProbe(s.name,pr);
    r.append(pr);
   }
   body.append(r);
  });
  note('MCP 服务器是 DSH 全局配置的；「测试」会连一次并报工具数，「停用/开启」立即生效。');
 }else if(view==='skills'){
  title.textContent='技能（按目录与预设列；勾选的写进首条消息）';back.hidden=false;
  if(ntSkillsLoading){
   const d=document.createElement('div');d.className='dload';d.textContent='正在列技能…';body.append(d);
  }else if(ntSkillsErr){
   const e=document.createElement('div');e.className='dempty';
   const h=document.createElement('h3');h.textContent='列不出技能';
   const p=document.createElement('p');p.textContent=ntSkillsErr;e.append(h,p);body.append(e);
  }else{
   const list=(ntSkillsData&&ntSkillsData.skills||[]).filter(s=>s.userInvocable!==false);
   if(!list.length){const e=document.createElement('div');e.className='dempty';
    const p=document.createElement('p');p.textContent='这个目录下没有可用技能。';e.append(p);body.append(e);}
   list.forEach(s=>{
    const r=document.createElement('button');r.className='shrow';
    const v=document.createElement('span');v.className='v';v.textContent='/'+s.name;
    if(s.modelInvocable===false){const b=document.createElement('span');b.className='stt';b.textContent='仅手动';v.append(' ',b);}
    if(s.description){const sub=document.createElement('div');sub.className='sub';sub.textContent=s.description;v.append(sub);}
    const ck=document.createElement('span');ck.className='chk';ck.textContent=ntSkills.indexOf(s.name)>=0?'✓':'';
    r.append(v,ck);
    r.onclick=()=>{
     const i=ntSkills.indexOf(s.name);
     if(i>=0)ntSkills.splice(i,1);else ntSkills.push(s.name);
     ntRender();
    };
    body.append(r);
   });
   if(list.length)note('列表含用户技能（~/.agents/skills）、当前目录的 .agents/skills / .dsh/skills 与插件/内置技能；勾选的会以 /名字 写进首条消息。');
  }
 }else if(view==='browse'){
  title.textContent='选择目录';back.hidden=false;
  ntRenderBrowse();
 }else if(view==='newdir'){
  title.textContent='新建子目录';back.hidden=false;
  ntRenderNewDir();
 }
}
function ntMcpState(s){
 if(Object.prototype.hasOwnProperty.call(ntMcpLocal,s.name)){
  const local=ntMcpLocal[s.name];
  // 目录重推后以真实状态为准（本地只是过渡态）。
  if(local!==s.state&&s.state!=='disabled'&&!(local==='disabled'&&s.state==='disabled')){
   if(local==='connecting'&&s.state!=='disabled'){delete ntMcpLocal[s.name];return s.state||'';}
   if(!(local==='disabled'&&s.state!=='disabled')){delete ntMcpLocal[s.name];return s.state||'';}
  }
  return local;
 }
 return s.state||'';
}
function ntMcpAction(name,action,btn){
 if(ntBusy)return;
 ntBusy=true;if(btn){btn.disabled=true;btn.textContent='…';}
 postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'mcp',action:action,name:name})
 .then(res=>{
  ntBusy=false;
  if(res.ok&&res.data&&res.data.ok!==false){
   ntMcpLocal[name]=action==='enable'?'connecting':'disabled';
   toast(name+(action==='enable'?' 已开启，连接中…':' 已停用'));
   load();
  }else{
   toast('没改成：'+((res.data&&res.data.error)||('HTTP '+res.status)),2600);
  }
  if(ntOpen)ntRender();
 });
}
function ntMcpProbe(name,btn){
 if(ntBusy)return;
 ntBusy=true;if(btn){btn.disabled=true;btn.textContent='…';}
 postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'mcp',action:'probe',name:name})
 .then(res=>{
  ntBusy=false;
  if(res.ok&&res.data&&res.data.ok!==false){
   const p=res.data.probe||{};
   toast(name+(p.ok?' 连通 · '+Math.round(p.durationMs||0)+'ms · '+((p.toolNames||[]).length)+' 个工具':' 不通：'+(p.message||'无响应')),3000);
  }else{
   toast(name+' 测试失败：'+((res.data&&res.data.error)||('HTTP '+res.status)),3000);
  }
  if(ntOpen)ntRender();
 });
}
function ntLoadSkills(){
 const seq=++ntSkillsSeq;
 ntSkillsLoading=true;ntSkillsErr='';ntSkillsData=null;
 // 带 agentPreset：新建任务还没会话，插件按所选预设的 standing 作用域列技能
 // （DSH 0.4 的技能提供者挂在预设作用域里，不带 scope 看不到 .agents/skills）。
 postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'skills',cwd:ntCwd,agentPreset:ntPreset||undefined})
 .then(res=>{
  if(seq!==ntSkillsSeq)return;  // 目录/预设已换：这次回包作废
  ntSkillsLoading=false;
  if(res.ok&&res.data&&res.data.ok!==false&&!res.data.pending){ntSkillsData=res.data;}
  else if(res.data&&res.data.pending)ntSkillsErr='正在列技能（上一次还没回），返回后再点一次';
  else ntSkillsErr=(res.data&&res.data.error)||('HTTP '+res.status);
  if(ntOpen&&ntView==='skills')ntRender();
 });
}
function ntModelName(m){
 const models=((STATE||{}).dispatch||{}).dshModels||[];
 for(const prov of models){
  if(prov.providerId===m.providerId){
   const d=(prov.details||{})[m.modelId]||{};
   return d.name||m.modelId;
  }
 }
 return m.modelId;
}
function ntModelEfforts(){
 if(!ntModel)return [];
 const models=((STATE||{}).dispatch||{}).dshModels||[];
 for(const prov of models){
  if(prov.providerId===ntModel.providerId){
   const d=(prov.details||{})[ntModel.modelId]||{};
   return d.efforts||[];
  }
 }
 return [];
}
function ntBrowseNorm(p){return String(p||'').replace(/\//g,'\\').replace(/\\+$/,'').toLowerCase();}
function ntBrowseTop(){
 const t=ntBrowseStack[ntBrowseStack.length-1];
 if(!t){ntBrowseData=null;ntBrowseLoading=false;return;}
 ntBrowseData=t.data||null;ntBrowsePath=t.path||'';ntBrowseLoading=!!t.loading;
}
// 浏览路径栈：进入一个目录 = 记一层，返回/侧滑 = 退一层。「层级」就是这
// 个栈加面包屑——之前 browse 只有当前目录一个槽，返回一下就直接回到表单。
function ntBrowseTo(path){
 const entry={path:String(path||''),data:null,loading:true};
 ntBrowseStack.push(entry);
 ntBrowsePath=entry.path;ntBrowseData=null;ntBrowseLoading=true;
 if(ntOpen&&ntView==='browse')ntRender();
 postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'browse',path:entry.path})
 .then(res=>{
)HTML") + QString::fromUtf8(R"HTML(  const wasTop=ntBrowseStack[ntBrowseStack.length-1]===entry;
  entry.loading=false;
  if(res.ok&&res.data&&res.data.ok!==false&&res.data.listing){
   entry.data=res.data.listing;
   entry.path=String(entry.data.path||entry.path||'');
   if(Array.isArray(entry.data.drives)&&entry.data.drives.length)ntDrives=entry.data.drives;
  }else{
   toast('打不开目录：'+((res.data&&res.data.error)||('HTTP '+res.status)),2600);
   const i=ntBrowseStack.indexOf(entry);
   if(i>=0)ntBrowseStack.splice(i,1);
  }
  if(wasTop){ntBrowseTop();if(ntOpen&&ntView==='browse')ntRender();}
 });
}
// 点面包屑 / 上一级：栈里已经有这一层就直接截到它；否则新开一层。
function ntBrowseJump(path){
 const want=ntBrowseNorm(path);
 for(let i=ntBrowseStack.length-1;i>=0;i--){
  if(ntBrowseNorm(ntBrowseStack[i].path)===want){
   ntBrowseStack.length=i+1;ntBrowseTop();ntRender();return;
  }
 }
 ntBrowseTo(path);
}
)HTML") + QString::fromUtf8(R"HTML(const NT_COLL=(typeof Intl!=='undefined'&&Intl.Collator)?new Intl.Collator('zh-Hans-CN',{numeric:true,sensitivity:'base'}):null;
function ntSortEntries(list){
 return list.slice().sort((a,b)=>{
  const an=String(a.name||''),bn=String(b.name||'');
  if(NT_COLL)return NT_COLL.compare(an,bn);
  return an<bn?-1:an>bn?1:0;
 });
}
function ntPickCwd(p){
 const path=String(p||'');
 if(!path)return;
 // 换目录＝可见/可调用的技能可能变（项目 .agents/skills 跟着目录走）：
 // 清掉旧清单与已选技能，避免把上一个目录勾的技能带进新任务。
 if(ntBrowseNorm(ntCwd)!==ntBrowseNorm(path)){ntSkills=[];ntSkillsData=null;ntSkillsErr='';ntSkillsSeq++;}
 ntCwd=path;ntSkillsData=null;ntView='form';ntRender();toast('已选择 '+path);
}
function ntRenderBrowse(){
 const body=$('ntBody'),foot=$('ntFoot'),back=$('ntBack');
 back.hidden=false;
 if(ntBrowseLoading){
  const d=document.createElement('div');d.className='dload';d.textContent='正在读目录…';body.append(d);return;
 }
 if(!ntBrowseData){
  // 第一屏按「磁盘 → 工作区 → 浏览本机目录」的层级排：盘符是最上一级。
  const drives=ntDriveList();
  if(drives.length){
   const sec=document.createElement('div');sec.className='mpsec';sec.textContent='磁盘';
   body.append(sec);
   const chips=document.createElement('div');chips.className='shchips';
   drives.forEach(d=>{
    const b=document.createElement('button');b.className='shchip';
    b.textContent=d.replace(/[\\/]+$/,'')||d;
    b.onclick=()=>ntBrowseTo(d);
    chips.append(b);
   });
   body.append(chips);
  }
  const ws=ntCat().workspaces||[];
  if(ws.length){
   const sec=document.createElement('div');sec.className='mpsec';sec.textContent='工作区';
   body.append(sec);
   ws.forEach(w=>{
    // 已有工作区是「一步选中」：整行点下去直接回表单，不再先进目录页、
    // 再点一次「选择这个目录」。想进去挑子目录走右侧的「浏览 ›」。
    const cur=ntBrowseNorm(w.path)===ntBrowseNorm(ntCwd);
    const r=document.createElement('div');r.className='shrow ntwsrow'+(cur?' on':'');
    const pick=document.createElement('button');pick.className='ntwspick';
    pick.setAttribute('aria-label','选择工作区 '+(w.title||w.path));
    if(cur)pick.setAttribute('aria-current','true');
    const v=document.createElement('span');v.className='v';v.textContent=w.title||w.path;
    if(w.title&&w.title!==w.path){const sub=document.createElement('div');sub.className='sub';sub.textContent=w.path;v.append(sub);}
    const ok=document.createElement('span');ok.className='fwd';ok.textContent=cur?'✓':'';
    pick.append(v,ok);pick.onclick=()=>ntPickCwd(w.path);
    const go=document.createElement('button');go.className='ntwsgo';go.textContent='浏览 ›';
    go.setAttribute('aria-label','浏览 '+w.path+' 的子目录');
    go.onclick=()=>ntBrowseTo(w.path);
    r.append(pick,go);body.append(r);
   });
  }
  const more=document.createElement('button');more.className='shrow';
  const mv=document.createElement('span');mv.className='v';mv.textContent='浏览本机目录…';
  const mf=document.createElement('span');mf.className='fwd';mf.textContent='›';
  more.append(mv,mf);more.onclick=()=>ntBrowseTo('');body.append(more);
  return;
 }
 const L=ntBrowseData;
 const drives=(L.drives&&L.drives.length?L.drives:ntDriveList()).filter(d=>d);
 if(drives.length){
  const sec0=document.createElement('div');sec0.className='mpsec';sec0.textContent='磁盘';
  body.append(sec0);
  const chips=document.createElement('div');chips.className='shchips';
  const curDrive=(L.path||'').slice(0,3).toUpperCase();
  drives.forEach(d=>{
   const b=document.createElement('button');b.className='shchip'+(d.toUpperCase()===curDrive?' on':'');
   b.textContent=d.replace(/[\\/]+$/,'')||d;
   b.onclick=()=>ntBrowseTo(d);
   chips.append(b);
  });
  body.append(chips);
 }
 // 当前位置：一行面包屑（根 → 当前），祖先可点回跳；与子目录行分开，
 // 不再把 crumbs 当目录项铺在列表里（那会把祖先、当前、子目录混在一起）。
 const crumbs=(L.crumbs||[]).filter(c=>c&&c.path).map(c=>({name:String(c.name||c.path),path:String(c.path)}));
 if(!crumbs.length||ntBrowseNorm(crumbs[crumbs.length-1].path)!==ntBrowseNorm(L.path)){
  const p=String(L.path||'');
  crumbs.push({name:p.replace(/[\\/]+$/,'').split(/[\\/]/).pop()||p,path:p});
 }
 const nav=document.createElement('nav');nav.className='ntcrumbs';nav.setAttribute('aria-label','当前位置');
 crumbs.forEach((c,i)=>{
  if(i){const s=document.createElement('span');s.className='ntsep';s.textContent='›';nav.append(s);}
  const b=document.createElement('button');b.className='ntcrumb'+(i===crumbs.length-1?' here':'');
  b.textContent=c.name;b.title=c.path;
  if(i===crumbs.length-1){b.disabled=true;b.setAttribute('aria-current','location');}
  else b.onclick=()=>ntBrowseJump(c.path);
  nav.append(b);
 });
 body.append(nav);
 const parent=crumbs.length>=2?crumbs[crumbs.length-2].path:'';
 if(parent){
  const up=document.createElement('button');up.className='shrow ntup';
  const uv=document.createElement('span');uv.className='v';uv.textContent='↑ 上一级';
  const un=document.createElement('div');un.className='sub';un.textContent=parent;uv.append(un);
  up.append(uv);up.onclick=()=>ntBrowseJump(parent);body.append(up);
 }
 const sec=document.createElement('div');sec.className='mpsec';sec.textContent='子目录';
 body.append(sec);
 const entries=ntSortEntries((L.entries||[]).filter(e=>!e.hidden));
 if(!entries.length){
  const e=document.createElement('div');e.className='shnote';e.textContent='（这个目录下没有子目录）';body.append(e);
 }
 entries.forEach(e=>{
  const r=document.createElement('button');r.className='shrow';
  const v=document.createElement('span');v.className='v';v.textContent=e.name;
  const f=document.createElement('span');f.className='fwd';f.textContent='›';
  r.append(v,f);r.onclick=()=>ntBrowseTo(e.path);body.append(r);
 });
 if(ntCaps().browse){
  const nd=document.createElement('button');nd.className='shrow';
  const nv=document.createElement('span');nv.className='v';nv.textContent='＋ 新建子目录…';
  nd.append(nv);nd.onclick=()=>{ntView='newdir';ntRender();};body.append(nd);
 }
 // 选择确认固定在底部（不随子目录列表滚走）：看当前面包屑，点就选它。
 const pick=document.createElement('button');pick.className='shbtn primary';pick.textContent='选择这个目录';
 pick.onclick=()=>ntPickCwd(L.path||ntBrowsePath);
 foot.append(pick);foot.hidden=false;
}
let ntNewDirName='';
function ntRenderNewDir(){
 const body=$('ntBody');
 const inp=document.createElement('input');inp.className='shtext';inp.id='ntDirName';
 inp.placeholder='目录名';inp.value=ntNewDirName;
 inp.oninput=()=>{ntNewDirName=inp.value;};
 body.append(inp);
 const sec=document.createElement('div');sec.className='shnote';
 sec.textContent='在 '+(ntBrowsePath||ntBrowseData&&ntBrowseData.path||'')+' 下创建。';
 body.append(sec);
 const foot=$('ntFoot');foot.replaceChildren();foot.hidden=false;
 const ok=document.createElement('button');ok.className='shbtn primary';ok.textContent='创建';
 ok.onclick=()=>{
  const nm=ntNewDirName.trim();
  if(!nm){toast('目录名不能为空');return;}
  ntBusy=true;ok.disabled=true;
  postResult({cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'browse',action:'mkdir',path:ntBrowsePath,parent:ntBrowsePath,name:nm})
  .then(res=>{
   ntBusy=false;
   if(res.ok&&res.data&&res.data.ok!==false){
    const p=res.data.path||res.data.listing&&res.data.listing.path||'';
    ntNewDirName='';ntView='browse';
    if(p){ntBrowseTo(p);return;}
    ntBrowseTo(ntBrowsePath);
   }else{
    ok.disabled=false;
    toast('创建失败：'+((res.data&&res.data.error)||('HTTP '+res.status)),2600);
   }
  });
 };
 const cancel=document.createElement('button');cancel.className='shbtn';cancel.textContent='取消';
 cancel.onclick=()=>{ntView='browse';ntRender();};
 foot.append(cancel,ok);
}
let ntDraft='';
function ntDraftText(){
 return ($('ntText')&&$('ntText').value!==undefined)?$('ntText').value:ntDraft;
}
function ntSyncSubmit(){
 const b=$('ntCreate');if(!b)return;
 b.disabled=ntBusy||!ntCwd;
}
function ntSubmit(){
 if(ntBusy||!ntCwd)return;
 const text=ntDraftText().trim();
 if(!text&&!ntSkills.length){toast('写一句任务，让 Agent 有活可干');return;}
 ntBusy=true;
 const btn=$('ntCreate');if(btn){btn.disabled=true;btn.textContent='正在新建…';}
 let full=ntSkills.map(n=>'/'+n).join(' ');
 if(text){full=full?(full+' '+text):text;}
 const body={cmd:'hostTask',exe:'DeepSeek Harness.exe',kind:'create',cwd:ntCwd,
  agentPreset:ntPreset||undefined,text:full};
 // DSH 的列表按工作区挂会话：所选目录正是工作区时带 workspaceId（仍带 cwd 供
 // 回执/显示用；插件只把 workspaceId 交给 sessionController.create）。
 const ntWs=(ntCat().workspaces||[]).find(w=>w&&w.id&&ntBrowseNorm(w.path)===ntBrowseNorm(ntCwd));
 if(ntWs)body.workspaceId=ntWs.id;
 if(ntModel){
  const m={providerId:ntModel.providerId,modelId:ntModel.modelId};
  if(ntModel.level)m.options={reasoningLevel:ntModel.level};
  body.model=m;
 }
 postResult(body).then(res=>{
  ntBusy=false;
  if(res.ok&&res.data&&res.data.ok!==false){
   toast('已新建会话'+(res.data.warning?'（'+res.data.warning+'）':''),3200);
   const created=res.data;
   ntDraft='';
   if(created.session_id){
    ntCloseSheet();
    // 面板那层历史直接换成聊天页：返回键从新会话退回派发页，不再经过面板。
    try{history.replaceState({v:VIEW_CHAT},'');}catch(_){}
    loadSessions(true);
    // 新建会话的投影/日志是异步落盘的：刚拿到 create 回执时 /m/sessions 可能
    // 还读不到这一条（2026-12-21 用户：新建任务的会话还没显示在 dsh 列表里）。
    // 立刻刷 + 稍后补两次，回到派发页时列表里就有它。
    setTimeout(()=>{loadSessions(true);},800);
    setTimeout(()=>{loadSessions(true);},2500);
    startChat('session',created.session_id,{exe:'DeepSeek Harness.exe',session:created.session_id,
     project:created.cwd||ntCwd,agentName:'DeepSeek Harness'});
   }else{
    ntDismiss();
    loadSessions(true);
   }
  }else{
   toast('没建成：'+((res.data&&res.data.error)||('HTTP '+res.status)),3200);
   if(ntOpen)ntRender();
  }
 });
}
// 系统返回键 / 侧边返回手势走的「上一步」：和左上角返回同一条路。
function ntGoBack(){
 // 目录浏览：先退一层目录（面包屑的「上一级」），到工作区首屏再退表单，
 // 别一按返回就从 D:\a\b\c 直跳回新建任务表单。
 if(ntView==='browse'&&ntBrowseStack.length){ntBrowseStack.pop();ntBrowseTop();ntRender();return;}
 if(ntView==='browse'){ntBrowseData=null;ntView='form';ntRender();return;}
 if(ntView==='newdir'){ntView='browse';ntRender();return;}
 ntView='form';ntRender();
}
$('ntClose').onclick=ntDismiss;
$('ntBack').onclick=ntGoBack;
$('sessNew').onclick=ntOpenSheet;
function render(){
 const work=(STATE||{}).work||{};
 const att=work.attention_count||0;
 // 计数变了弹一下，扫一眼就知道又压了一条。
 const cnt=$('tabCount');const prev=cnt.textContent;
 cnt.hidden=!att;cnt.textContent=String(att);
 if(att&&prev!==String(att)){cnt.classList.remove('bump');void cnt.offsetWidth;cnt.classList.add('bump');}
 const inChat=!!chatId;
 $('tabbar').hidden=inChat;
 $('pchat').hidden=!inChat;
 $('multiSw').hidden=inChat||tab!==0;  // 多选开关只在待办页有意义
 $('pwork').hidden=inChat||tab!==0;
 document.body.classList.toggle('worktab',!inChat&&tab===0);
 $('pdispatch').hidden=inChat||tab!==1;
 $('papps').hidden=inChat||tab!==2;
 document.querySelectorAll('#tabbar .tab').forEach((b,i)=>{
  const on=i===tab;b.classList.toggle('active',on);
  if(on)b.setAttribute('aria-current','page');else b.removeAttribute('aria-current');
 });
 if((inChat||tab!==1)&&AGENT_EDIT){AGENT_EDIT=false;hideAgUndo();}
 if(inChat){renderChatFrame();return;}
 if(ntOpen&&(inChat||tab!==1))ntDismiss();
 if(tab===0)renderWork();
 else if(tab===1){
  renderDispatch();syncNewTaskBtn();
  if(!CATALOG&&!catalogLoading&&Date.now()-catalogAt>5000)loadSessions();
 }else renderApps();
}
function adopt(s){
  // 相同 state 不再清空结构签名：2.5s 轮询不该把整列卡片重建一遍。
  // 新建任务面板的子页也一样不重画：adopt 每 2.5 秒跑一次，重画会
  // replaceChildren 掉「新建子目录」输入框，安卓输入法立即收起（2026-12-25）。
  // 各子页该刷新时由自己的异步回调调 ntRender()。
  STATE=s;
  applyTheme(s.theme||{});
  render();
}
$('sessRefresh').onclick=()=>{
 $('sessRefresh').disabled=true;
 loadSessions(true).finally(()=>{$('sessRefresh').disabled=false;});
};
$('agentEditBtn').onclick=()=>{
 AGENT_EDIT=!AGENT_EDIT;
 if(!AGENT_EDIT)hideAgUndo();
 dispatchSig='';renderDispatch();
};
$('agUndoBtn').onclick=()=>{const fn=agUndoFn;hideAgUndo();if(fn)fn();};
$('agUndoClose').onclick=hideAgUndo;
document.querySelectorAll('#tabbar .tab').forEach(b=>{
 b.onclick=()=>{
  tab=+b.dataset.tab;
  if(tab===1&&(!CATALOG||Date.now()-catalogAt>15000))loadSessions();
  render();
 };
});
$('appsAdd').onclick=apOpenForm;
$('appsEdit').onclick=apToggleEdit;
$('appsRestore').onclick=()=>apOpenConfirm('restore');
$('appsRescan').onclick=apRescan;
$('apClose').onclick=apClose;
$('apCancel').onclick=apClose;
$('apSave').onclick=apSaveForm;
$('apConfirmBtn').onclick=apConfirmSubmit;
$('apFilter').oninput=e=>{
 AP_EDIT.filter=e.target.value||'';
 const c=$('apFilterClear');if(c)c.hidden=!AP_EDIT.filter;
 apRenderSources();
};
$('apFilterClear').onclick=()=>{
 AP_EDIT.filter='';$('apFilter').value='';
 $('apFilterClear').hidden=true;
 apRenderSources();$('apFilter').focus();
};
$('apName').oninput=()=>{apSetFieldError('apNameErr','');apValidate();};
$('apPath').oninput=()=>{
 apSetFieldError('apPathErr','');apValidate();
 apUpdateSelection();apUpdatePicked();
};
$('apSrcList').onscroll=apUpdateFade;
)HTML") + QString::fromUtf8(R"HTML(document.querySelectorAll('#apForm .aptab').forEach(b=>{
 b.onclick=()=>apSetSource(b.dataset.src);
});
$('apMask').onclick=e=>{if(e.target===$('apMask'))apClose();};
async function pairFromLink(c){
 // 已配对浏览器（有效设备 cookie）再带配对码打开：直接进应用并清掉地址栏的码，
)HTML") + QString::fromUtf8(R"HTML( // 不再 POST /m/pair 新增一条记录（重复扫码/刷新是重复项的主要来源）。
 let paired=false;
 try{
  const r=await fetch('/m/state',{cache:'no-store',signal:timeoutSignal(8000)});
  paired=r.ok;
 }catch(e){}
 if(paired){
  try{history.replaceState(null,'',location.pathname);}catch(e){pairTech('replaceState: '+errText(e));}
  startPoll();
 }else{
  doPair(c);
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
)HTML") + QString::fromUtf8(R"HTML(    const k=document.createElement('span');k.className='ick';k.setAttribute('aria-hidden','true');k.innerHTML=MSEL_SVG_CHECK;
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
  if(m.btn.disabled!==m.sel.disabled)m.btn.disabled=m.sel.disabled;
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

initModernSelects({historyBack:true});
(function(){
 $('pairName').value=autoName();
 ensureDeviceId();
 const m=location.hash.match(/pair=([^&]+)/);
 if(m){let c=m[1];try{c=decodeURIComponent(c);}catch(e){}
  $('pairCode').value=c;pairFromLink(c);}
 else{startPoll();}
})();
</script></body></html>)HTML");
}
