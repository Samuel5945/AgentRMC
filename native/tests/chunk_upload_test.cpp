// 分片上传落盘内核（core/ChunkUpload）的离线矩阵。
//
// 为什么这些断言必须存在：这段逻辑原来是「每片落一个小文件、done 时按序拼」，
// 现在改成「按偏移直写同一个 .part、done 只校验 + 改名」。改动的风险全在
// 顺序与边界上——乱序写、重复写、最后一片不满、大小不符、超时残局。这些在
// 手机上一条条试太贵（8GB 文件要真传），所以在这里用临时目录锁死。

#include "core/ChunkUpload.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <cstdio>

namespace {

int checks = 0;
bool ok = true;

void check(bool cond, const char *what, const QByteArray &context = QByteArray()) {
    ++checks;
    if (cond) {
        std::printf("PASS %s\n", what);
        return;
    }
    ok = false;
    std::printf("FAIL %s", what);
    if (!context.isEmpty()) {
        std::printf(" | %s", context.constData());
    }
    std::printf("\n");
}

// 造一份可校验的测试字节：第 i 个字节 = i & 0xFF，便于定位错位。
QByteArray pattern(int size) {
    QByteArray out(size, '\0');
    for (int i = 0; i < size; ++i) {
        out[i] = static_cast<char>(i & 0xFF);
    }
    return out;
}

QByteArray readAll(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return QByteArray();
    }
    return f.readAll();
}

}  // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    Q_UNUSED(app)

    QTemporaryDir temp;
    if (!temp.isValid()) {
        std::fprintf(stderr, "FAIL: 临时目录建不出来\n");
        return 1;
    }
    const QString dir = temp.path();

    // 1. 顺序写满 → done 拼对 + 正式文件名 + 大小。
    {
        ChunkUpload up;
        const QByteArray data = pattern(20);  // chunkSize=8MB，所以只有 1 片
        const ChunkUpload::Init init = up.init(dir, QStringLiteral("a.bin"), data.size());
        check(init.ok, "init ok", init.error.toUtf8());
        check(init.chunks == 1, "init chunks=1");
        check(up.write(init.uploadId, 0, data), "write chunk 0");
        const ChunkUpload::Done done = up.done(init.uploadId);
        check(done.ok, "done ok", done.error.toUtf8());
        check(done.size == data.size(), "done size matches");
        check(done.name == QStringLiteral("a.bin"), "done keeps the name");
        check(readAll(done.path) == data, "bytes intact");
        check(!QFileInfo::exists(up.partPath(init.uploadId)),
              "part file renamed away");
        check(!QFileInfo::exists(dir + "/.part-leftover"), "no stray part");
        QFile::remove(done.path);
    }

    // 2. 乱序写（分片并发就是这个顺序）：先写最后一片，再补前面的。
    {
        ChunkUpload up;
        // 造一个 3 片的文件：2*8MB + 1 字节。
        const qint64 size = 2LL * 8 * 1024 * 1024 + 1;
        const ChunkUpload::Init init = up.init(dir, QStringLiteral("b.bin"), size);
        check(init.ok && init.chunks == 3, "init 3 chunks",
              QByteArray::number(init.chunks));
        // 只验最后一片（1 字节）与第一片，跳过中间片 → done 报缺片。
        check(up.write(init.uploadId, 2, QByteArray("Z")), "write last chunk first");
        check(up.write(init.uploadId, 0, QByteArray(8 * 1024 * 1024, 'A')),
              "write first chunk after");
        const ChunkUpload::Done partial = up.done(init.uploadId);
        check(!partial.ok, "done refuses incomplete upload");
        check(partial.missing.size() == 1 && partial.missing.at(0).toInt() == 1,
              "missing names chunk 1",
              QByteArray::number(partial.missing.size()));
        // 补上缺的那片再 done。
        check(up.write(init.uploadId, 1, QByteArray(8 * 1024 * 1024, 'B')),
              "write missing chunk");
        const ChunkUpload::Done done = up.done(init.uploadId);
        check(done.ok, "done ok after filling the gap", done.error.toUtf8());
        const QByteArray all = readAll(done.path);
        check(all.size() == size, "out-of-order size intact",
              QByteArray::number(all.size()));
        check(all.left(4) == QByteArray("AAAA"), "chunk 0 landed at offset 0");
        check(all.mid(8 * 1024 * 1024, 4) == QByteArray("BBBB"),
              "chunk 1 landed at its own offset");
        check(all.right(1) == QByteArray("Z"), "last chunk landed at the tail");
        QFile::remove(done.path);
    }

    // 3. 重复写同一片（重试）：幂等，不破坏别的片。
    {
        ChunkUpload up;
        const qint64 size = 8LL * 1024 * 1024 + 4;
        const ChunkUpload::Init init = up.init(dir, QStringLiteral("c.bin"), size);
        check(init.ok && init.chunks == 2, "init 2 chunks");
        up.write(init.uploadId, 0, QByteArray(8 * 1024 * 1024, 'A'));
        up.write(init.uploadId, 1, QByteArray("XXXX"));
        // 同一片重写（模拟超时重传）：内容换成新的，偏移不变。
        check(up.write(init.uploadId, 1, QByteArray("YYYY")), "rewrite chunk 1");
        const ChunkUpload::Done done = up.done(init.uploadId);
        check(done.ok, "done ok after rewrite", done.error.toUtf8());
        const QByteArray all = readAll(done.path);
        check(all.right(4) == QByteArray("YYYY"), "rewrite wins, no duplication");
        check(all.size() == size, "rewrite keeps size",
              QByteArray::number(all.size()));
        QFile::remove(done.path);
    }

    // 4. 边界：序号越界 / 分片超出文件大小 / 未知会话，全部拒绝且不崩。
    {
        ChunkUpload up;
        const ChunkUpload::Init init =
            up.init(dir, QStringLiteral("d.bin"), 16);
        check(init.ok && init.chunks == 1, "init small file");
        QString err;
        check(!up.write(init.uploadId, 1, QByteArray("x"), &err),
              "index out of range rejected");
        check(err.contains(QStringLiteral("越界")), "range error named",
              err.toUtf8());
        check(!up.write(init.uploadId, 0, QByteArray(32, 'x'), &err),
              "chunk bigger than file rejected");
        check(err.contains(QStringLiteral("超出")), "oversize error named",
              err.toUtf8());
        check(!up.write(QStringLiteral("nope"), 0, QByteArray("x"), &err),
              "unknown session rejected");
        check(!up.done(QStringLiteral("nope")).ok, "done unknown session fails");
        up.abort(init.uploadId);
        check(up.sessionCount() == 0, "abort drops the session");
    }

    // 5. 空文件 / 空目录 / 空名：init 阶段就该拒，不要建出 0 字节会话。
    {
        ChunkUpload up;
        check(!up.init(dir, QStringLiteral("e.bin"), 0).ok, "zero size rejected");
        check(!up.init(QString(), QStringLiteral("e.bin"), 10).ok,
              "empty dir rejected");
        check(!up.init(dir, QString(), 10).ok, "empty name rejected");
        check(up.sessionCount() == 0, "no session created on reject");
    }

    // 6. 超时残局：sweep 清掉 .part，不留垃圾。
    {
        ChunkUpload up;
        const ChunkUpload::Init init =
            up.init(dir, QStringLiteral("f.bin"), 32);
        check(init.ok, "init for sweep");
        const QString part = up.partPath(init.uploadId);
        check(QFileInfo::exists(part), "part exists before sweep");
        up.sweep(QDateTime::currentMSecsSinceEpoch() + 2 * 60 * 60 * 1000,
                 60LL * 60 * 1000);
        check(up.sessionCount() == 0, "sweep drops stale session");
        check(!QFileInfo::exists(part), "sweep removes the part file");
    }

    // 7. 同名旧文件：done 时直接覆盖，不报错也不留两份。
    {
        ChunkUpload up;
        const QString name = QStringLiteral("g.bin");
        QFile old(dir + QLatin1Char('/') + name);
        old.open(QIODevice::WriteOnly);
        old.write("OLD");
        old.close();
        const ChunkUpload::Init init = up.init(dir, name, 4);
        up.write(init.uploadId, 0, QByteArray("NEW!"));
        const ChunkUpload::Done done = up.done(init.uploadId);
        check(done.ok, "done overwrites existing file", done.error.toUtf8());
        check(readAll(done.path) == QByteArray("NEW!"), "new bytes win");
        QFile::remove(done.path);
    }

    std::printf(ok ? "ALL PASS chunk-upload (%d checks)\n"
                   : "FAIL chunk-upload (%d checks)\n",
                checks);
    std::fflush(stdout);
    return ok ? 0 : 1;
}
