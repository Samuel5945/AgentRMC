#pragma once

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QString>
#include <QVector>

// 一件需要跟踪的宿主 Agent 工作。不是 Agent 运行时，只是桌宠侧的
// 「谁在干什么、卡在哪、是否需要人」索引。
struct WorkItem {
    QString id;
    QString source;      // hook / mcp / voice / dispatch / live
    QString agentExe;    // WorkBuddyAI.exe ...
    QString sessionId;   // 宿主会话 id；老宿主可能没有
    QString project;     // 工作目录；没有就空
    QString kind;        // permission / question / stop / progress
    QString stage;       // needs-me / review / working / done
    QString title;       // 气泡标题（宿主名）
    QString message;
    QString raiseExe;
    QString dedupeKey;
    QDateTime createdAt;
    QDateTime updatedAt;
    QDateTime attentionSince;
    bool done = false;

    // 从进入「要人」那一刻起等了多久（秒）；不在注意力档返回 -1。
    // 排序和「等了多久」都要看这个，不能看 updatedAt——进度一直在动，
    // 人却还没被叫回来。
    qint64 waitedSecs(const QDateTime &now) const;
    // 挂着「进行中」但很久没有任何动静：宿主可能早就悄悄结束或被关了，
    // 继续显示成「在跑」是把未知说成已知。
    bool staleWorking(const QDateTime &now) const;
};

// JSON 文件持久化 + 去重。先做 MVP：一个文件、最多 200 条，够桌面单用户用；
// 以后要换 SQLite 时 UI/桥接接口不用变。
// 扫描器看到的「正在更新」宿主会话快照（纯值类型，供 syncLiveSessions 对账）。
struct LiveSessionHit {
    QString agentExe;
    QString sessionId;
    QString project;
    QString title;      // 卡片标题（宿主显示名，调用方给，保持 WorkItems 不依赖 GUI/Win32）
    QString message;    // 可选活动文案；空则落默认「正在处理」
    QDateTime activityAt;  // 会话最近一次写入时间（UTC）
};

class WorkItemStore {
public:
    explicit WorkItemStore(QString path);

    bool load(QString *error = nullptr);
    bool save(QString *error = nullptr) const;

    // 同一 session + kind（有 tool_use_id 时再加它）在 8 秒内视为同一条，
    // 避免 hook 重投/重复触发把列表刷成两份。stop 会顺手结束同 session 的
    // 旧 needs-me 项，避免授权提醒永远挂着。
    //
    // 认领老工单时，会话身份优先于宿主身份：来件带 session_id 就只认同一个
    // session；不带才退回按宿主＋项目认，且同宿主只有一个候选时才认领——
    // 并行开两个会话时，「按宿主名猜」会把 A 的进度写到 B 的卡上。
    // echoOnly：桥事件自动回应的专用口径（2026-11-19，长思考轮 RMC 不再
    // 「静默」）——progress 只刷已存在的 working 卡：无卡不建（裁决 2 延伸，
    // 不为随手聊天长待办）、不碰 needs-me（人要做的文案不被「思考中」顶掉，
    // 等位计时照走），对不上就安静返回空。默认 false：Agent 主动上报等
    // 既有语义不变（可建卡、可把 blocked/needs-me 推进回 working）。
    WorkItem upsert(const QString &source, const QString &agentExe,
                    const QString &sessionId, const QString &project,
                    const QString &kind, const QString &title,
                    const QString &message, const QString &raiseExe,
                    const QString &eventId = QString(),
                    bool echoOnly = false);

    const QVector<WorkItem> &items() const { return items_; }
    int attentionCount() const;
    // 只数「待处理 needs-me」：手机底部红点口径（不含待验收 review 与进行中 working）。
    int needsMeCount() const;
    // 把一批当前正在更新的会话对账进列表：无活卡且未被销账抑制时建 working 卡
    //（source="live"）；不顶 needs-me，review 之后有新写入才转回 working；
    // source="live" 的 working 卡超过静默阈值无任何信号自动结案。纯内存心跳不落盘，
    // 仅卡片增/减/阶段变化才 save。返回界面可见状态是否有变化。供 8s 扫描与单测直调。
    bool syncLiveSessions(const QVector<LiveSessionHit> &hits,
                          const QDateTime &now = QDateTime::currentDateTimeUtc());
    int openCount() const;

    // 列表顺序：等你处理 > 待验收 > 进行中；同一档里「先开始等人的」在前，
    // 这样一条进度不会把整个列表洗一遍牌。只回未结案的。
    QVector<WorkItem> displayOrder() const;

    // 宿主 Agent 主动汇报（MCP 工具 pet_work_update）：
    //   progress → working / blocked → needs-me / ready → review。
    // 复用 upsert 的去重与「同 session 生命周期合并」，不另起一套状态机。
    // stage 认不出来时返回 id 为空的 WorkItem，调用方据此回 400。
    static QString kindForReport(const QString &stage);
    WorkItem report(const QString &agentExe, const QString &raiseExe,
                    const QString &sessionId, const QString &project,
                    const QString &stage, const QString &title,
                    const QString &message);

    bool ack(const QString &id);
    // 用户已经选好了答案 / 授权（插件已确认送达）：把对应那张「等你处理」
    // (needs-me) 卡翻回「进行中」(working)。宿主接着跑时 progress 回声只认
    // working 卡（echoOnly），翻回后这些回声才又认得到它；列表也不再把它
    // 算作待我处理。只动未结案且当前正是 needs-me 的卡，返回是否改了。
    bool resumeAfterAnswer(const QString &id);
    // 只改活卡的正文（不碰档位）：派发轮晚到的回复补到已经「待验收/等你处理」
    // 的卡上，别把注意力状态降回进行中。没有活卡返回 false。
    bool updateLiveMessage(const QString &sessionId, const QString &message);
    bool resolveSession(const QString &sessionId,
                        const QString &keepId = QString(),
                        bool includeReview = false);
    bool resolveReviews(const QString &sessionId,
                        const QString &keepId = QString());
    bool clearFinished();

    QString toJson() const;
    QString path() const { return path_; }

    static QString stageForKind(const QString &kind);

private:
    void prune();
    // 同一会话只留一张活卡：把该 session 其它未结案记录翻篇（不分档位——
    // 一条旧提示、一次验收、一个进度，状态变了就不该并排挂着）。
    bool closeOtherStates(const QString &sessionId, const QString &keepId);
    static QJsonObject toJson(const WorkItem &item);
    static WorkItem fromJson(const QJsonObject &obj);

    QString path_;
    QVector<WorkItem> items_;
    // 每个 session 最近一次「正在更新」信号（扫描 mtime / turn-start / progress 回声），
    // 只在内存里给 live 卡静默超时判用，不写进 JSON。
    QHash<QString, QDateTime> liveBeatAt_;
};
