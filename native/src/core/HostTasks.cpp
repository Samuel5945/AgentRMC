#include "core/HostTasks.h"

#include <QEventLoop>
#include <QUuid>

namespace {
constexpr qint64 kPollMs = 1000;
}

HostTasks::HostTasks(QObject *parent, qint64 timeoutMs)
    : QObject(parent), defaultTimeoutMs_(timeoutMs) {
    timer_ = new QTimer(this);
    // 生产超时 40s，1s 轮询足够；测试把超时缩小时让间隔跟着缩，否则 poll
    // 触发不到（与 SessionDeleteQueue 同一做法）。
    timer_->setInterval(defaultTimeoutMs_ < kPollMs * 4
                            ? qMax<qint64>(25, defaultTimeoutMs_ / 4)
                            : kPollMs);
    connect(timer_, &QTimer::timeout, this, &HostTasks::poll);
}

QString HostTasks::jobKey(const QJsonObject &payload) {
    // 同一种「动同一处」的件在途时不重复排：连点两下「开启 MCP github」、
    // 「列同一目录」只发一次。建会话（create）每次都不同，绝不合并。
    const QString kind = payload.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("create")) {
        return QString();
    }
    QString key = kind;
    // sessionId / agentPreset 也进 key：同一个目录在不同会话/预设下技能目录
    // 可能不同（列表按预设作用域取），不能把后到的请求当重复件并掉。
    for (const char *field : {"action", "name", "path", "cwd", "agentPreset", "sessionId"}) {
        const QString v =
            payload.value(QString::fromLatin1(field)).toString().trimmed();
        if (!v.isEmpty()) {
            key += QLatin1Char('|') + v;
        }
    }
    return key;
}

QString HostTasks::enqueue(const QString &agentExe, const QJsonObject &payload,
                           qint64 timeoutMs) {
    if (agentExe.trimmed().isEmpty()) {
        return QString();
    }
    const QString kind = payload.value(QStringLiteral("kind")).toString().trimmed();
    if (kind.isEmpty()) {
        return QString();
    }
    const QString key = jobKey(payload);
    if (!key.isEmpty()) {
        for (auto it = jobs_.constBegin(); it != jobs_.constEnd(); ++it) {
            if (!it->done &&
                it->agentExe.compare(agentExe, Qt::CaseInsensitive) == 0 &&
                jobKey(it->payload) == key) {
                return QString();  // 在途重复：调用方当成「已经在处理」
            }
        }
    }
    Job job;
    job.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    job.agentExe = agentExe;
    job.payload = payload;
    job.timeoutMs = timeoutMs > 0 ? timeoutMs : defaultTimeoutMs_;
    job.clock.start();
    jobs_.insert(job.id, job);
    if (!timer_->isActive()) {
        timer_->start();
    }
    return job.id;
}

QJsonArray HostTasks::takePending(const QString &agentExe) {
    QJsonArray out;
    if (agentExe.trimmed().isEmpty()) {
        return out;
    }
    for (auto it = jobs_.begin(); it != jobs_.end(); ++it) {
        if (it->done || it->handed) {
            continue;
        }
        if (it->agentExe.compare(agentExe, Qt::CaseInsensitive) != 0) {
            continue;
        }
        it->handed = true;  // 一次取件：ack 或超时前不重复下发
        QJsonObject o = it->payload;
        o.insert(QStringLiteral("task_id"), it->id);
        out.append(o);
    }
    return out;
}

bool HostTasks::ack(const QJsonObject &reply) {
    const QString taskId = reply.value(QStringLiteral("task_id")).toString().trimmed();
    auto it = jobs_.find(taskId);
    if (it == jobs_.end() || it->done) {
        return false;  // 不认识 / 已超时收尾：调用方回 404
    }
    it->done = true;
    it->ok = reply.value(QStringLiteral("ok")).toBool();
    it->reply = reply;
    const QString id = it->id;
    const bool ok = it->ok;
    const QJsonObject r = it->reply;
    jobs_.remove(id);
    emit finished(id, ok, r);
    if (jobs_.isEmpty() && timer_->isActive()) {
        timer_->stop();
    }
    return true;
}

void HostTasks::poll() {
    const QStringList ids = jobs_.keys();
    for (const QString &id : ids) {
        auto it = jobs_.find(id);
        if (it == jobs_.end() || it->done) {
            continue;
        }
        if (it->clock.elapsed() <= it->timeoutMs) {
            continue;
        }
        Job job = *it;
        jobs_.erase(it);
        QJsonObject reply{
            {QStringLiteral("task_id"), job.id},
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"),
             job.handed
                 ? QStringLiteral("DSH 插件取了件但没回执（那一步没落地）——重开 "
                                  "DeepSeek Harness 再试")
                 : QStringLiteral("DSH 插件没来取件（DeepSeek Harness 没开或插件没加载）")}};
        emit finished(job.id, false, reply);
    }
    if (jobs_.isEmpty() && timer_->isActive()) {
        timer_->stop();
    }
}

bool HostTasks::wait(const QString &taskId, int timeoutMs, QJsonObject *reply) {
    auto it = jobs_.constFind(taskId);
    if (it == jobs_.constEnd()) {
        return false;
    }
    bool got = false;
    QJsonObject result;
    QEventLoop loop;
    QObject::connect(this, &HostTasks::finished, &loop,
                     [&](const QString &id, bool ok, const QJsonObject &r) {
                         if (id != taskId) {
                             return;
                         }
                         got = true;
                         result = r;
                         if (!ok && result.value(QStringLiteral("ok")).isUndefined()) {
                             result.insert(QStringLiteral("ok"), false);
                         }
                         loop.quit();
                     });
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    if (!got) {
        loop.exec();
    }
    if (reply != nullptr) {
        *reply = result;
    }
    return got;
}
