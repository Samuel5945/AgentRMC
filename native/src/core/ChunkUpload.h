#pragma once

#include <QHash>
#include <QJsonArray>
#include <QSet>
#include <QString>

// 分片上传的落盘内核（手机 → PC 大文件）。
//
// 为什么单独抽出来：这段是「并发 4 路 + 断点续传」的全部正确性所在，而它原来
// 长在 MainWindow 里——MainWindow 不进任何测试目标，于是只能靠手机真机手测。
// 抽成纯文件逻辑后可以拿临时目录离线跑矩阵（乱序写、重复写、缺片、超时残局）。
//
// 落盘策略（2026-11-29 改）：分片**按偏移直写进同一个 .part 文件**。
//   旧做法：每片落一个小文件，done 时按序读一遍拼成正式文件——8GB 文件等于
//   多写一份、多读一份，还占双份磁盘。
//   新做法：init 时预分配 .part 到目标大小，每片 seek 到 index*chunkSize 写入；
//   done 只校验「片齐 + 大小对」，然后同卷改名成正式文件（瞬间完成）。
// 并发安全：每片各自开一个 QFile 句柄、各自 seek 自己的区间，互不重叠。
class ChunkUpload {
public:
    static constexpr int kDefaultChunkSize = 8 * 1024 * 1024;

    struct Init {
        bool ok = false;
        QString uploadId;
        int chunkSize = kDefaultChunkSize;
        int chunks = 0;
        int received = 0;
        QString error;
    };
    struct Done {
        bool ok = false;
        QString path;
        QString name;
        qint64 size = 0;
        QJsonArray missing;  // 缺片序号（最多 64 个，够前端补传）
        QString error;
    };

    // 建会话：在 dir 下预分配 <uploadId>.part。name 是最终文件名（调用方已清洗）。
    Init init(const QString &dir, const QString &name, qint64 size);

    // 写一片。重复写同一片幂等（覆盖同一区间）；乱序写也可以。
    bool write(const QString &uploadId, int index, const QByteArray &data,
               QString *error = nullptr);

    // 校验 + 改名成正式文件。缺片时 ok=false 且带 missing。
    Done done(const QString &uploadId);

    void abort(const QString &uploadId);

    // 清掉 idleMs 内没动静的残局（手机半路退出的遗留）。
    void sweep(qint64 nowMs, qint64 idleMs);

    int sessionCount() const { return sessions_.size(); }
    // 测试用：当前会话的 .part 路径。
    QString partPath(const QString &uploadId) const;

private:
    struct Session {
        QString partPath;
        QString name;
        qint64 total = 0;
        int chunkSize = kDefaultChunkSize;
        int chunks = 0;
        QSet<int> got;
        qint64 lastAt = 0;
    };
    QHash<QString, Session> sessions_;
};
