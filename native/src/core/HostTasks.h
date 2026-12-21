#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>

// 宿主任务通道（2026-12-20，参考 dsh-go 的「新建任务 / 选 MCP / 选技能」）：
// DSH 的 agentrmc-bridge Host 插件在进程内调宿主服务（sessionController.create
// 等），原生端不需要碰 DSH 的窗口和前台焦点。通道照搬 SessionDeleteQueue：
// native 入队 → 桥/插件轮询取件（GET /task/pending）→ 插件执行 → POST /task/ack。
//
// 四类任务（item.kind）：
//   create  建会话：{cwd|workspaceId, agentPreset?, text?, model?}
//           → {session_id, agent_preset, cwd, warning?}
//   skills  按目录列技能：{cwd?} → {skills:[{name,description,whenToUse,...}]}
//   mcp     主机级 MCP 操作：{action:'enable'|'disable'|'probe'|'restart', name}
//   browse  列目录：{path?} → {listing:{path,home,crumbs,entries,truncated}}
//
// 插件不在（宿主没开 / 插件过旧）时由 timeoutMs 兜底收尾，绝不假装成功。
class HostTasks final : public QObject {
    Q_OBJECT

public:
    explicit HostTasks(QObject *parent = nullptr,
                       qint64 timeoutMs = 40000);

    // 入队；返回 task_id（空串 = 参数不全/重复在途）。同 kind+name+path 的
    // 在途件不重复排队（连点两下「开启」只发一次）。
    QString enqueue(const QString &agentExe, const QJsonObject &payload,
                    qint64 timeoutMs = 0);

    // 插件轮询取件：一次取走该宿主未下发项（标记 handed，等 ack/超时）。
    QJsonArray takePending(const QString &agentExe);

    // 插件回执：{task_id, ok, error?, ...}。不认识（超时后晚到/重复）返回 false。
    bool ack(const QJsonObject &reply);

    // 同步等一条任务的终态（把嵌套事件循环跑起来，最多 timeoutMs）。
    // 返回 true = 收到回执（无论 ok 与否，结果在 reply 里）；false = 超时。
    bool wait(const QString &taskId, int timeoutMs, QJsonObject *reply);

signals:
    void finished(const QString &taskId, bool ok, const QJsonObject &reply);

private:
    struct Job {
        QString id;
        QString agentExe;
        QJsonObject payload;  // 原样带给插件（kind 等字段）
        QElapsedTimer clock;
        qint64 timeoutMs = 40000;
        bool handed = false;
        bool done = false;
        bool ok = false;
        QJsonObject reply;
    };

    void poll();
    static QString jobKey(const QJsonObject &payload);

    QHash<QString, Job> jobs_;
    QTimer *timer_ = nullptr;
    qint64 defaultTimeoutMs_ = 40000;
};