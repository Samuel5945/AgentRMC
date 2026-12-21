#pragma once

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QJsonObject>
#include <QObject>
#include <QString>

#include <functional>

class QTcpServer;
class QTcpSocket;

// 本机 Agent（ZCode / Qoder 等）与桌宠的交互口：监听 127.0.0.1:45915——
//   POST /notify  {"event":"stop|permission|...","title":...,"message":...,
//                  "speech":"Qoder 等你确认","raise":"ZCode.exe",
//                  "session_id":"...","project":"...","event_id":"...",
//                  "plugin_version":"0.3.7"}
//                 → notify()：桌宠冒气泡（不出声），收起时走托盘；
//                   raise 给定时把该进程映像名的窗口拉到前台（谁发的就拉谁）
//   POST /speak   {"message":"..."} → notify(kind="speak")：气泡 + TTS 朗读
//   GET  /state   → 200 + 桌宠状态 JSON（pet_visible/listening/tts_ready/...）
//   GET  /work-items → 注意力队列 JSON（attention_count / items）
//   POST /work-items/ack {"id":"..."} → 标记一条待办已处理
//   POST /work-items/update {"stage":"progress|blocked|ready","message":"...",
//                  "title":"WorkBuddy AI","raise":"WorkBuddyAI.exe",
//                  "session_id":"...","project":"..."}
//                 → 宿主 Agent 主动汇报阶段（MCP 工具 pet_work_update）。
//                   progress 只落工单；blocked / ready 走提醒通道（气泡 + 语音，
//                   要人动手的事必须喊到），同一件事 hook 的 stop 不会再念一遍。
//   POST /command {"action":"音量调到 50","confirm":false}
//                 → 系统控制（音量/亮度/媒体/电源），与语音命令同一套实现。
//                   200 执行成功；400 说法不认识；403 开关关着；
//                   409 危险动作（关机/重启/睡眠/休眠）缺 confirm:true。
//   GET  /workers → 当前在跑的 Worker 列表（alive / foreground / 待办计数）
//   GET  /health  → 桥接 / 待补投 / Worker / 最近事件健康快照
//   GET  /dispatch/pending?exe=<映像名> → DSH 定向派发取件：待注入清单 JSON 数组
//   POST /dispatch/ack {"dispatch_id":..,"ok":true|false,"error":".."}
//                 → 插件注入回执：ok=投递成立（durable inbox），false=守卫拒绝
//   GET  /control/pending?exe=<映像名> → 停止生成 / 插话取件：待执行控制件
//                   [{control_id, session_id, action:"stop"|"steer", text?}]
//   POST /control/ack {"control_id":..,"ok":true|false,"error":".."}
//                 → 控制回执：ok=宿主已受理（cancel/steer 已调）；false 带原因
//   GET  /model/pending?exe=<映像名> → 会话级换模型取件：待切换件
//                   [{model_id, session_id, providerId, modelId, options?}]
//   POST /model/ack {"model_id":..,"ok":true|false,"error":".."}
//                 → 切换回执：ok=agent.model.select 已追加（下一步生效）；
//                   false 带原因（会话没打开 / 模型不在目录 / 版本不匹配）
//   POST /models {"exe","providers":[{providerId,name,models:[..],details}]}
//                 → 宿主可切换模型目录（DSH 插件与 OpenSquilla 桥共用这条口）
//   POST /live/sessions {"exe":..,"open":[会话id],"running":[会话id]}
//                 → 插件上报活会话/正在跑的会话：派发页据此标「没打开」，
//                   聊天页据此把发送键切成「停止」、有正文时改走插话
//   GET  /task/pending?exe=<映像名> → 宿主任务取件（新建会话 / 列技能 / MCP /
//                   列目录）：待执行清单 JSON 数组
//   POST /task/ack {"task_id":..,"ok":true|false,...} → 任务回执（结果字段随
//                   task 类型回传：session_id / skills / probe / listing …）
//   POST /task/catalog {"exe","presets":[...],"mcp":[...],"workspaces":[...],
//                   "capabilities":{...}} → 插件推的「新建任务」目录
//   GET  /delete/pending?exe=<映像名> → OpenSquilla 真删取件：待执行清单
//                 （桥拿 sessions.delete 走网关官方 RPC，宿主侧真删不进回收站）
//   POST /delete/ack {"delete_id":..,"ok":true|false,"error":".."}
//                 → 删除回执：ok=网关确认删除；false 带原因（未知会话/被拒）
//   GET  /cursor/state → Agent 专用虚拟指针的状态（visible/agent/x/y/...）。
//   POST /cursor/move  {"x":..,"y":..,"duration_ms":..,"agent":"DSH","hold_ms":..}
//                 → 把指针挪过去（只画，不动系统光标）。
//   POST /cursor/click {"x":..,"y":..,"button":"left|right|middle|double",
//                  "backend":"auto|uia|post","duration_ms":..,"agent":..}
//                 → 挪过去并点击：UIA 语义调用优先，退化为向目标窗口投递
//                   WM_*BUTTON* 消息。全程不动系统光标（用户的手和 Agent 同时
//                   能用的前提）。返回 {"ok","clicked","backend","verified",
//                   "target"}；点不成就 ok:false/409，绝不偷偷改用真光标。
//   POST /cursor/hide {"fade_ms":..} / POST /cursor/show {} → 收起 / 唤出指针。
// 纯回环、只此一用；端口被占就放弃监听，不影响主功能。
class AgentBridge final : public QObject {
    Q_OBJECT

public:
    static constexpr quint16 kPort = 45915;

    explicit AgentBridge(QObject *parent = nullptr);
    // 起监听；失败（端口被占等）返回 false。
    bool start(quint16 port = kPort);
    bool isRunning() const { return server_ != nullptr; }
    // 实际监听地址：桥必须是回环（无鉴权本机 IPC）。lanweb_test 拿它锁死
    // 「别顺手改成 Any」——暴露到局域网的是 LanWebServer，不是这个口。
    QHostAddress serverAddress() const;
    // GET /state 的应答来源（主窗接到 VoicePet::stateJson 上）；缺省回 "{}"。
    void setStateProvider(std::function<QString()> provider);
    // GET /work-items 的应答来源；缺省回空队列。
    void setWorkItemsProvider(std::function<QString()> provider);
    // POST /work-items/ack 的处理器；返回 false 表示 id 不存在。
    void setWorkItemAckHandler(std::function<bool(const QString &)> handler);
    // POST /work-items/update 的处理器；返回给 MCP 工具看的 JSON
    // （{"ok":true,"id":...,"stage":...} 或 {"ok":false,"error":...}）。
    void setWorkItemUpdateHandler(
        std::function<QJsonObject(const QJsonObject &)> handler);
    // POST /command 的处理器；返回 {"ok":bool,"code":200|400|403|409,...}，
    // code 直接当 HTTP 状态用（危险命令缺确认 = 409，开关关着 = 403）。
    void setCommandHandler(
        std::function<QJsonObject(const QJsonObject &)> handler);
    // GET /workers 的应答来源。
    void setWorkersProvider(std::function<QString()> provider);
    // GET /health 的应答来源。
    void setHealthProvider(std::function<QString()> provider);
    // GET /dispatch/pending?exe=<映像名> 的应答来源：DSH 插件轮询取件，
    // 返回 JSON 数组文本（可空数组）。
    void setDispatchPendingProvider(
        std::function<QString(const QString &exe)> provider);
    // POST /dispatch/ack 的处理器：{"dispatch_id":..,"ok":true|false,"error":".."}
    // （插件注入成功 / 守卫拒绝的回执）。返回 false = dispatch_id 不认识。
    void setDispatchAckHandler(
        std::function<bool(const QJsonObject &)> handler);
    // GET /delete/pending?exe 的应答来源：OpenSquilla 真删队列取件（一次取走，
    // 未 ack 前不重发），返回 JSON 数组文本。
    void setDeletePendingProvider(
        std::function<QString(const QString &exe)> provider);
    // POST /delete/ack 的处理器：{"delete_id":..,"ok":..,"error":..}。
    // 返回 false = delete_id 不认识（超时兜底后晚到），回 404。
    void setDeleteAckHandler(
        std::function<bool(const QJsonObject &)> handler);
    // GET /control/pending?exe 的应答来源：停止生成/插话队列取件（一次取走，
    // 未 ack 前不重发），返回 JSON 数组文本。
    void setControlPendingProvider(
        std::function<QString(const QString &exe)> provider);
    // POST /control/ack 的处理器：{"control_id":..,"ok":..,"error":..}。
    // 返回 false = control_id 不认识（超时后晚到），回 404。
    void setControlAckHandler(
        std::function<bool(const QJsonObject &)> handler);
    // POST /live/sessions 的处理器：插件上报活会话/运行中的会话（派发页与
    // 聊天页据此判断「能不能派」「要不要把发送键切成停止」）。
    void setLiveSessionsHandler(std::function<void(const QJsonObject &)> handler);
    // GET /model/pending?exe 的应答来源：会话级换模型取件（一次取走，未 ack
    // 前不重发），返回 JSON 数组文本。
    void setModelPendingProvider(
        std::function<QString(const QString &exe)> provider);
    // POST /model/ack 的处理器：{"model_id":..,"ok":..,"error":..}。
    // 返回 false = model_id 不认识（超时后晚到），回 404。
    void setModelAckHandler(
        std::function<bool(const QJsonObject &)> handler);
    // POST /requests 的处理器：DSH 插件推送某会话当前待答请求（B1 只读展示）
    // {"exe","session_id","project","requests":[{kind,id,toolName?,reason?,questions?}]}。
    void setRequestsHandler(std::function<void(const QJsonObject &)> handler);
    // POST /models 的处理器：外部桥（OpenSquilla）推宿主可切换的模型目录
    // {"exe","providers":[{providerId,name,models:[..]}]}。回 204；
    // 没 handler 也回 204，别让桥以为失败反复重试。
    void setModelsHandler(std::function<void(const QJsonObject &)> handler);
    // GET /task/pending?exe=<映像名> 的应答来源：宿主任务取件（新建会话 /
    // 列技能 / MCP 开关 / 列目录），返回 JSON 数组文本（可空数组）。
    void setTaskPendingProvider(
        std::function<QString(const QString &exe)> provider);
    // POST /task/ack 的处理器：任务回执。返回 false = task_id 不认识（超时后
    // 晚到 / 重复 ack），调用方回 404。
    void setTaskAckHandler(std::function<bool(const QJsonObject &)> handler);
    // POST /task/catalog 的处理器：插件推的预设 / MCP / 工作区清单。
    void setTaskCatalogHandler(std::function<void(const QJsonObject &)> handler);
    // GET /request-answer/pending?exe=<映像名>&session=<会话> 的应答来源（B2）：
    // 插件轮询取走手机/桌面下发的应答件，返回 JSON 数组文本（可空数组）。
    // session 可空：不按会话过滤（DSH 老用法）；bridge 系并发 hook 必带。
    void setAnswerPendingProvider(
        std::function<QString(const QString &exe, const QString &session)>
            provider);
    // POST /request-answer/ack 的处理器：{"answer_id":..,"ok":true|false,"error":..}
    // （插件应答结果回执）。返回 false = answer_id 不认识。
    void setAnswerAckHandler(std::function<bool(const QJsonObject &)> handler);
    // GET /cursor/state 的应答来源（Agent 指针的可见性/位置/署名）。
    void setCursorStateProvider(std::function<QString()> provider);
    // POST /cursor/{move,click,hide,show} 的处理器：返回 {"ok":bool,"code":200|400|409}，
    // code 直接当 HTTP 状态用（点不到目标 = 409，参数不合法 = 400）。
    void setCursorHandler(std::function<QJsonObject(const QJsonObject &)> handler);

signals:
    // kind：/notify 透传 event 字段；/speak 固定为 "speak"。
    // raise：/notify 的可选进程映像名（"/speak" 恒为空，念话不抢前台）。
    // sessionId / project / eventId：可选，给 Work Item 去重和分组用。
    // pluginVersion：发这条通知的 agentrmc-bridge 是哪一版（hook 自己读包里的
    //   VERSION）。空 = 宿主没带（旧插件）。它是唯一能证明「哪一版代码真的在跑」
    //   的读数——注册表只说明盘上装成哪版，宿主不重启还是旧代码。
    // speech：只给语音念的短文案（带宿主名，不含工具名/路径）。空就退回念 message。
    //   气泡和工单仍用 message——「等你确认 Bash：D:\…」看着有用，念出来是噪音。
    // noRaise：payload 带 "no_raise":true（决策式授权 hook）→ 出声提醒保留，
    //   但不把宿主窗口拽到前台——人正盯着桌宠卡片作答，拽走等于把卡片作废。
    // reply：bridge hook 的 stop 随 payload 带的回复第一句（非空时原生端直接
    //   用作待办卡文案，跳过 lastReply 主线程全文读）。
    // bubble：payload 带 "bubble":false（ZCode 选方案只读卡流程）→ 不出普通
    //   气泡，卡片本身就是那条通知；缺省 true。
    void notify(const QString &kind, const QString &title,
                const QString &message, const QString &raise,
                const QString &sessionId, const QString &project,
                const QString &eventId, const QString &pluginVersion,
                const QString &speech, bool noRaise, const QString &reply,
                bool bubble);

private:
    void onConnected();
    void onReadable(QTcpSocket *socket);
    // 回一条响应并关连接；带 body 时给 Content-Type。
    void finish(QTcpSocket *socket, const char *status,
                const QByteArray &body = QByteArray(),
                const char *contentType = nullptr);
    void dropSocket(QTcpSocket *socket);

    QTcpServer *server_ = nullptr;
    QHash<QTcpSocket *, QByteArray> buffers_;
    std::function<QString()> stateProvider_;
    std::function<QString()> workItemsProvider_;
    std::function<bool(const QString &)> workItemAckHandler_;
    std::function<QJsonObject(const QJsonObject &)> workItemUpdateHandler_;
    std::function<QJsonObject(const QJsonObject &)> commandHandler_;
    std::function<QString()> workersProvider_;
    std::function<QString()> healthProvider_;
    std::function<QString(const QString &exe)> dispatchPendingProvider_;
    std::function<bool(const QJsonObject &)> dispatchAckHandler_;
    std::function<QString(const QString &exe)> deletePendingProvider_;
    std::function<bool(const QJsonObject &)> deleteAckHandler_;
    std::function<QString(const QString &exe)> controlPendingProvider_;
    std::function<bool(const QJsonObject &)> controlAckHandler_;
    std::function<QString(const QString &exe)> modelPendingProvider_;
    std::function<bool(const QJsonObject &)> modelAckHandler_;
    std::function<void(const QJsonObject &)> liveSessionsHandler_;
    std::function<void(const QJsonObject &)> requestsHandler_;
    std::function<void(const QJsonObject &)> modelsHandler_;
    std::function<QString(const QString &exe)> taskPendingProvider_;
    std::function<bool(const QJsonObject &)> taskAckHandler_;
    std::function<void(const QJsonObject &)> taskCatalogHandler_;
    std::function<QString(const QString &exe, const QString &session)>
        answerPendingProvider_;
    std::function<bool(const QJsonObject &)> answerAckHandler_;
    std::function<QString()> cursorStateProvider_;
    std::function<QJsonObject(const QJsonObject &)> cursorHandler_;
};
