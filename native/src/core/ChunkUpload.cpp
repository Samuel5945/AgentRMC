#include "core/ChunkUpload.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

namespace {
qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }
}  // namespace

ChunkUpload::Init ChunkUpload::init(const QString &dir, const QString &name,
                                    qint64 size) {
    Init out;
    if (dir.isEmpty()) {
        out.error = QStringLiteral("定位不到会话目录");
        return out;
    }
    if (name.isEmpty()) {
        out.error = QStringLiteral("文件名为空");
        return out;
    }
    if (size <= 0) {
        out.error = QStringLiteral("文件是空的");
        return out;
    }
    if (!QDir().mkpath(dir)) {
        out.error = QStringLiteral("建目录失败");
        return out;
    }
    const QString uploadId = QUuid::createUuid().toString(QUuid::Id128);
    Session s;
    s.partPath = dir + QStringLiteral("/.") + uploadId + QStringLiteral(".part");
    s.name = name;
    s.total = size;
    s.chunkSize = kDefaultChunkSize;
    s.chunks = static_cast<int>((size + s.chunkSize - 1) / s.chunkSize);
    s.lastAt = nowMs();
    // 预分配：分片按偏移直写，预分配能让磁盘连续分配、少碎片，也把「磁盘不够」
    // 提前暴露在 init 阶段而不是传到一半才炸。
    {
        QFile part(s.partPath);
        if (!part.open(QIODevice::WriteOnly) || !part.resize(size)) {
            part.close();
            QFile::remove(s.partPath);
            out.error = QStringLiteral("建临时文件失败（磁盘空间不够？）");
            return out;
        }
        part.close();
    }
    sessions_.insert(uploadId, s);
    out.ok = true;
    out.uploadId = uploadId;
    out.chunkSize = s.chunkSize;
    out.chunks = s.chunks;
    out.received = 0;
    return out;
}

bool ChunkUpload::write(const QString &uploadId, int index,
                        const QByteArray &data, QString *error) {
    const auto fail = [error](const QString &msg) {
        if (error != nullptr) {
            *error = msg;
        }
        return false;
    };
    auto it = sessions_.find(uploadId);
    if (it == sessions_.end()) {
        return fail(QStringLiteral("上传会话不存在（可能已超时）"));
    }
    Session &s = *it;
    if (index < 0 || index >= s.chunks) {
        return fail(QStringLiteral("分片序号越界"));
    }
    const qint64 offset = static_cast<qint64>(index) * s.chunkSize;
    if (offset + data.size() > s.total) {
        return fail(QStringLiteral("分片超出文件大小"));
    }
    QFile f(s.partPath);
    if (!f.open(QIODevice::ReadWrite) || !f.seek(offset) ||
        f.write(data) != data.size()) {
        return fail(QStringLiteral("写分片失败"));
    }
    f.close();
    s.got.insert(index);
    s.lastAt = nowMs();
    return true;
}

ChunkUpload::Done ChunkUpload::done(const QString &uploadId) {
    Done out;
    auto it = sessions_.find(uploadId);
    if (it == sessions_.end()) {
        out.error = QStringLiteral("上传会话不存在（可能已超时）");
        return out;
    }
    const Session s = *it;
    if (s.got.size() != s.chunks) {
        out.error = QStringLiteral("分片不全");
        for (int i = 0; i < s.chunks && out.missing.size() < 64; ++i) {
            if (!s.got.contains(i)) {
                out.missing.append(i);
            }
        }
        return out;
    }
    QFile part(s.partPath);
    if (!part.open(QIODevice::ReadOnly)) {
        out.error = QStringLiteral("分片文件打不开");
        return out;
    }
    const qint64 actual = part.size();
    part.close();
    if (actual != s.total) {
        out.error = QStringLiteral("分片大小不符");
        return out;
    }
    const QString finalPath =
        QFileInfo(s.partPath).absolutePath() + QLatin1Char('/') + s.name;
    QFile::remove(finalPath);  // 同名旧文件（极少）直接覆盖
    if (!QFile::rename(s.partPath, finalPath)) {
        out.error = QStringLiteral("改名失败");
        return out;
    }
    sessions_.erase(it);
    out.ok = true;
    out.path = finalPath;
    out.name = s.name;
    out.size = s.total;
    return out;
}

void ChunkUpload::abort(const QString &uploadId) {
    auto it = sessions_.find(uploadId);
    if (it == sessions_.end()) {
        return;
    }
    QFile::remove(it->partPath);
    sessions_.erase(it);
}

void ChunkUpload::sweep(qint64 now, qint64 idleMs) {
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (now - it->lastAt > idleMs) {
            QFile::remove(it->partPath);
            it = sessions_.erase(it);
        } else {
            ++it;
        }
    }
}

QString ChunkUpload::partPath(const QString &uploadId) const {
    const auto it = sessions_.constFind(uploadId);
    return it == sessions_.constEnd() ? QString() : it->partPath;
}
