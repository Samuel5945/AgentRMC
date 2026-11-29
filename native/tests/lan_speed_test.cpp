// 局域网传输速度基线（离线、回环）：把 LanWebServer 起在临时端口上，用真实
// HTTP 请求量一遍下载与上传的吞吐。
//
// 为什么单独做一个测速程序而不是塞进 lanweb_test：
//   lanweb_test 断言的是**契约**（状态码/头/字节对不对），它不该因为机器快慢
//   而变红。速度是另一个问题：改前改后各跑一次，用同一台机器、同一个文件大小
//   对比才有意义。
//
// 用法：
//   AgentRMCLanSpeedTest.exe [MB]          下载+上传各测一遍（默认 64MB）
//   AgentRMCLanSpeedTest.exe [MB] --range  只测并行 Range 下载（4 路）
//
// 口径：
//   - 回环（127.0.0.1），量的是**服务端实现**的开销，不含 WiFi 与手机。
//     真机 Wi-Fi 速度一定低于这里的数字，但改前改后的**比值**是有意义的。
//   - 上传走分片并发（与服务端 4 路一致）；下载走整包与 4 路 Range 两种。

#include "core/LanWebServer.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTcpSocket>
#include <QTimer>

#include <cstdio>

namespace {

// 一个连接：发请求 → 收全 → 回调字节数与耗时。
struct FetchResult {
    qint64 bytes = 0;
    qint64 ms = 0;
    QByteArray head;
    bool ok = false;
};

void fetch(quint16 port, const QByteArray &raw,
           std::function<void(const FetchResult &)> done) {
    auto *socket = new QTcpSocket();
    auto *buf = new QByteArray();
    auto *timer = new QElapsedTimer();
    timer->start();
    QObject::connect(socket, &QTcpSocket::connected, socket,
                     [socket, raw] { socket->write(raw); });
    QObject::connect(socket, &QTcpSocket::readyRead, socket,
                     [socket, buf] { buf->append(socket->readAll()); });
    QObject::connect(socket, &QTcpSocket::disconnected, socket,
                     [socket, buf, timer, done] {
                         FetchResult r;
                         r.ms = timer->elapsed();
                         const int hdrEnd = buf->indexOf("\r\n\r\n");
                         r.head = hdrEnd >= 0 ? buf->left(hdrEnd) : *buf;
                         r.bytes = hdrEnd >= 0 ? buf->size() - hdrEnd - 4 : 0;
                         r.ok = buf->startsWith("HTTP/1.1 200") ||
                                buf->startsWith("HTTP/1.1 206");
                         done(r);
                         delete buf;
                         delete timer;
                         socket->deleteLater();
                     });
    socket->connectToHost(QHostAddress::LocalHost, port);
}

QByteArray cookieHeader(const QByteArray &token) {
    return "Cookie: armc_dev=" + token + "\r\n";
}

double mbps(qint64 bytes, qint64 ms) {
    if (ms <= 0) {
        return 0;
    }
    return (static_cast<double>(bytes) / (1024.0 * 1024.0)) /
           (static_cast<double>(ms) / 1000.0);
}

}  // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const qint64 mb = argc > 1 ? QByteArray(argv[1]).toLongLong() : 64;
    const bool rangeOnly = argc > 2 &&
                           QByteArray(argv[2]) == QByteArray("--range");
    if (mb <= 0 || mb > 2048) {
        std::fprintf(stderr, "MB 取值 1..2048\n");
        return 2;
    }
    QTemporaryDir temp;
    if (!temp.isValid()) {
        std::fprintf(stderr, "FAIL: 临时目录建不出来\n");
        return 1;
    }
    const qint64 size = mb * 1024 * 1024;
    const QString path = temp.filePath("payload.bin");
    {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly)) {
            std::fprintf(stderr, "FAIL: 造不出测试文件\n");
            return 1;
        }
        // 4MB 一块反复写，比逐字节快得多；内容不重要，量的是吞吐。
        QByteArray block(4 * 1024 * 1024, '\0');
        for (int i = 0; i < block.size(); ++i) {
            block[i] = static_cast<char>(i & 0xFF);
        }
        qint64 written = 0;
        while (written < size) {
            const qint64 want = qMin<qint64>(block.size(), size - written);
            f.write(block.constData(), want);
            written += want;
        }
    }

    LanWebServer lan;
    QByteArray token;
    lan.setInboxFileProvider([&](const QJsonObject &) {
        LanWebServer::Download out;
        out.ok = true;
        out.name = QStringLiteral("payload.bin");
        out.contentType = QByteArray("application/octet-stream");
        out.filePath = path;
        out.size = size;
        return out;
    });
    // 上传侧要接生产同款 provider：流式边收边写盘。不接的话会落到「整包进
    // 内存」的兜底分支（64MB 上限、慢一个数量级），量出来的数不代表线上。
    QString upPath = temp.filePath("uploaded.bin");
    lan.setUploadStreamProviders(
        [upPath](const QJsonObject &, const QString &) { return upPath; },
        [](const QJsonObject &, const QString &tmp, const QString &name) {
            return QJsonObject{{QStringLiteral("ok"), true},
                               {QStringLiteral("code"), 200},
                               {QStringLiteral("path"), tmp},
                               {QStringLiteral("name"), name}};
        });
    if (!lan.start(0)) {
        std::fprintf(stderr, "FAIL: 服务没监听起来\n");
        return 1;
    }
    const quint16 port = lan.port();
    lan.beginPairing();
    const QByteArray code = lan.pairingInfo().value(QStringLiteral("code")).toString().toUtf8();

    auto *phase = new int(0);
    // 配对 → 拿令牌 → 测速。用一次性 QTimer 链，避免嵌套。
    auto step = std::make_shared<std::function<void()>>();
    auto pairReq = [&, code] {
        QByteArray body =
            QByteArray("{\"code\":\"") + code + "\",\"name\":\"speed\"}";
        QByteArray raw = "POST /m/pair HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                         "X-Requested-With: fetch\r\nContent-Type: application/json\r\n"
                         "Content-Length: " + QByteArray::number(body.size()) +
                         "\r\n\r\n" + body;
        fetch(port, raw, [&, step](const FetchResult &r) {
            const QByteArray head = r.head;
            const int at = head.indexOf("Set-Cookie: armc_dev=");
            if (at >= 0) {
                const int s = at + QByteArray("Set-Cookie: armc_dev=").size();
                const int e = head.indexOf(';', s);
                token = head.mid(s, e - s);
            }
            if (token.isEmpty()) {
                std::fprintf(stderr, "FAIL: 配对没拿到令牌\n");
                QCoreApplication::exit(1);
                return;
            }
            (*step)();
        });
    };

    const QByteArray pathq =
        "/m/file?session=s&project=D%3A%2Fw&name=payload.bin";

    *step = [&, step, phase, pathq, rangeOnly] {
        switch ((*phase)++) {
            case 0: {
                // HEAD 探活：页面每次点下载前都会发。改前它把整个文件读进内存
                // 只为拿一个 Content-Length，改后只 open 取 size。
                QByteArray raw = "HEAD " + pathq +
                                 " HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
                                 cookieHeader(token) + "\r\n";
                fetch(port, raw, [&, step](const FetchResult &r) {
                    std::printf("head probe      : %6lld ms\n",
                                static_cast<long long>(r.ms));
                    std::fflush(stdout);
                    (*step)();
                });
                return;
            }
            case 1:
                // 下载整包（单连接）。
                if (rangeOnly) {
                    (*step)();
                    return;
                }
                {
                    QByteArray raw = "GET " + pathq +
                                     " HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
                                     cookieHeader(token) + "\r\n";
                    fetch(port, raw, [&, step](const FetchResult &r) {
                        std::printf("download single : %6.1f MB/s  (%lld bytes in %lld ms)\n",
                                    mbps(r.bytes, r.ms),
                                    static_cast<long long>(r.bytes),
                                    static_cast<long long>(r.ms));
                        std::fflush(stdout);
                        (*step)();
                    });
                }
                return;
            case 2: {
                // 下载 4 路并行 Range：这正是手机页大文件走的路径。
                const int parts = 4;
                const qint64 seg = (size + parts - 1) / parts;
                auto *left = new int(parts);
                auto *got = new qint64(0);
                auto *t0 = new QElapsedTimer();
                t0->start();
                auto *slowest = new qint64(0);
                for (int i = 0; i < parts; ++i) {
                    const qint64 s = i * seg;
                    const qint64 e = qMin(s + seg, size) - 1;
                    QByteArray raw =
                        "GET " + pathq + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
                        cookieHeader(token) + "Range: bytes=" +
                        QByteArray::number(s) + "-" + QByteArray::number(e) +
                        "\r\n\r\n";
                    fetch(port, raw, [&, step, left, got, t0, slowest](const FetchResult &r) {
                        *got += r.bytes;
                        *slowest = qMax(*slowest, r.ms);
                        if (--(*left) > 0) {
                            return;
                        }
                        const qint64 wall = t0->elapsed();
                        std::printf("download range x4: %6.1f MB/s  (%lld bytes in %lld ms)\n",
                                    mbps(*got, wall),
                                    static_cast<long long>(*got),
                                    static_cast<long long>(wall));
                        std::fflush(stdout);
                        delete left;
                        delete got;
                        delete t0;
                        delete slowest;
                        (*step)();
                    });
                }
                return;
            }
            case 3: {
                // 上传：流式整包（单连接）。
                // QFile 必须放堆上：下面两个 lambda 都要在请求结束（disconnected）
                // 时才用，栈上的对象在 case 块结束时就已经析构了（第一版就这样
                // 0xC0000005 崩的，与生产代码无关，是测速脚本自己的坑）。
                QByteArray raw = "POST /m/upload?session=s&project=D%3A%2Fw"
                                 " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                                 "X-Requested-With: fetch\r\n"
                                 "X-AgentRMC-Filename: up.bin\r\n"
                                 "Content-Type: application/octet-stream\r\n"
                                 "Content-Length: " + QByteArray::number(size) +
                                 "\r\n" + cookieHeader(token) + "\r\n";
                auto *f = new QFile(path);
                f->open(QIODevice::ReadOnly);
                auto *socket = new QTcpSocket();
                auto *t0 = new QElapsedTimer();
                t0->start();
                // 关键：服务端和客户端在同一个线程里。客户端一旦 waitForBytesWritten
                // 就会把事件循环堵死，服务端永远收不到数据 → 互相等待。
                // 所以这里只用 readyWrite 驱动的非阻塞写（bytesWritten 回调里续喂）。
                auto *pump = new std::function<void()>();
                *pump = [socket, f, pump] {
                    while (socket->bytesToWrite() < 4 * 1024 * 1024 &&
                           !f->atEnd()) {
                        const QByteArray block = f->read(1024 * 1024);
                        if (block.isEmpty()) {
                            break;
                        }
                        socket->write(block);
                    }
                };
                QObject::connect(socket, &QTcpSocket::connected, socket,
                                 [socket, raw, pump] {
                                     socket->write(raw);
                                     (*pump)();
                                 });
                QObject::connect(socket, &QTcpSocket::bytesWritten, socket,
                                 [pump](qint64) { (*pump)(); });
                auto *buf = new QByteArray();
                QObject::connect(socket, &QTcpSocket::readyRead, socket,
                                 [socket, buf] { buf->append(socket->readAll()); });
                QObject::connect(socket, &QTcpSocket::disconnected, socket,
                                 [socket, buf, t0, f, pump, step, size] {
                                     std::printf("upload   single : %6.1f MB/s  (%lld bytes in %lld ms)\n",
                                                 mbps(size, t0->elapsed()),
                                                 static_cast<long long>(size),
                                                 static_cast<long long>(t0->elapsed()));
                                     std::fflush(stdout);
                                     f->close();
                                     delete f;
                                     delete pump;
                                     delete buf;
                                     delete t0;
                                     socket->deleteLater();
                                     (*step)();
                                 });
                socket->connectToHost(QHostAddress::LocalHost, port);
                return;
            }
            default:
                lan.stop();
                std::printf("done\n");
                std::fflush(stdout);
                QCoreApplication::exit(0);
                return;
        }
    };
    pairReq();
    return app.exec();
}
