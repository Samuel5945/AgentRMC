#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMainWindow>
#include <QSet>

#include <memory>

#include "core/ChunkUpload.h"
#include "core/LanWebServer.h"
#include "core/Profiles.h"
#include "core/SystemControl.h"
#include "core/WorkItems.h"

class QCloseEvent;
class QAction;
class QFileInfo;
class SessionDispatch;
class SessionDeleteQueue;
class HostTasks;
class QComboBox;
class QDragEnterEvent;
struct UpdateInfo;
class QDropEvent;
class QLabel;
class QListWidget;
class QPushButton;
class QScrollArea;
class QStackedWidget;
class QSystemTrayIcon;
class QTabWidget;
class QTableWidget;
class QTimer;
class QToolButton;
class QWidget;
class AgentBridge;
class LanWebServer;
class InputEngine;
class WorkWebView;
class AppPage;
class KeymapPage;
class GuideDialog;
class AgentBridgeDialog;
class RemotePanel;
class Toast;
class DispatchPicker;
class VoiceController;
class VoicePet;
class CursorOverlay;
class VoiceWindow;
class WaveformButton;

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(bool withTray, const QString &pin = QString(),
                        bool autoListen = true, QWidget *parent = nullptr);

    // 启动时的可见性：手动启动开窗，首次运行再弹引导；--tray（开机自启）只留托盘。
    void showOnStartup(bool startHidden);
    // 把主界面叫回来（托盘点击、第二次启动、托盘菜单）。
    void wake();
    // 标题栏最大化按钮 / 双击标题栏：最大化 ↔ 还原（全屏中先退全屏）。
    void toggleMaximize();
    // 把窗口拉回当前屏的可用区：改分辨率 / 换缩放 / 换屏之后无边框窗不会自己缩，
    // 窗口比屏大时顶栏右侧那排（检查更新/主题/新手引导 + 最小化/最大化/关闭）
    // 就跑到屏幕外＝用户报的「顶栏显示不全」。最小尺寸跟着屏走，并重喂 WebView
    // 边界（换分辨率后子窗尺寸可能停在旧值，页面按旧宽度排版同样会裁掉顶栏右侧）。
    void fitToScreen();

protected:
    void closeEvent(QCloseEvent *event) override;
    // 捕获「第二次启动」广播的自定义消息，把窗口叫回来。
    bool nativeEvent(const QByteArray &eventType, void *message,
                     qintptr *result) override;
    // 模型包直接拖进窗口就能装（窗口级拦截，落在哪个子控件上都行）。
    bool eventFilter(QObject *obj, QEvent *event) override;
    // 窗口态（最大化/全屏）变化时同步标题栏按钮字形。
    void changeEvent(QEvent *event) override;

private:
    QWidget *buildHeader();
    QWidget *buildRemoteCard();
    QWidget *buildVoiceCard();
    // 左栏下块切换：遥控器卡 ↔ 嵌入语音主界面；选择持久化 left_panel_voice。
    void setLeftPanel(bool voicePage);
    QWidget *buildWorkPage();
    QWidget *buildLogPage();
    QWidget *buildSystemPage();
    QWidget *buildGuidePage();
    void refreshWorkItems();
    void raiseSelectedWork();
    void ackSelectedWork();
    void raiseWorkItem(const QString &id);
    // 回到该待办对应的 Agent：有窗口就切过去，窗口没了先启动宿主（Electron
    // 单实例，再启一次就是叫到前台）。返回 false = 没能送到人跟前——
    // 宿主不在应用表里或启动失败，调用方据此别把提醒销掉。
    bool bringToAgent(const QString &id);
    // 双击一行：回到对应 Agent；「等你处理 / 待验收」这种顺手标为已处理
    // （点进去看＝已经看过，提醒不该再挂着），进行中不动。
    void openWorkItem(const QString &id);
    // WebView2 外壳：推一份完整状态过去，收回来的动作在这里分发。
    QString webShellState();
    // 局域网手机遥控（M1）：/m/state 的裁剪版状态（work/health/events/theme/
    // dispatch/meta），与外壳同一份数据源，不下发系统/按键等重交互页。
    QString lanShellState();
    // 聊天页：点待办进会话记录（电脑外壳与手机共用 SessionTranscript 读取器，
    // 打开即最新一页，旧记录往上翻按页加载）。chatState 给外壳，lanTranscript
    // 给 /m/transcript?id=&offset=&limit=。
    QJsonObject chatState();
    QJsonObject chatStateFor(const QString &id, int offset = 0, int limit = 50);
    // 聊天页底部「正在干什么」实时行：宿主长轮里 transcript 没有新行，靠进行中
    // 那张卡的最新活动回声 + 本轮已跑时长撑住页面（手机/桌面同一份 JSON）。
    // firstPage=false（上翻旧页）时不带，免得实时行跟着旧页跑。
    QJsonObject liveLine(const QString &sessionId, qint64 runningSinceMs,
                         const QString &runningText, const QString &lastMessageAt,
                         bool firstPage) const;
    // B2：给推送来的待答请求标可答性（只有 question 能内联应答）。
    QJsonArray requestsWithAnswerable(const QString &sessionId) const;
    // B2/B3：把一条应答落收件箱（聊天页 answer 与桌宠交互卡共用）。返回拒绝原因，
    // 空串=已排队。kind 从待答清单认（question/approval），不信调用方自报。
    QString enqueueAnswer(const QString &workItemId, const QString &requestId,
                          const QJsonArray &answers, const QString &outcome);
    // 重启对账：工单落盘、待答请求账只在内存，重启后磁盘上的「等你处理」卡还在
    // 但它对应的请求已经没账可查（点了只会得到「已不在待答清单」）。判据是
    // **插件已在线 + 该会话在账里没有待答**：插件只推有待答的会话，所以「没被
    // 推送」本身就等于「没有待答」，据此归档重启前遗留的注意力卡。
    void reconcileLegacyAttention();
    // 幽灵 working 卡对账：DSH 对出错/停止/删会话的收尾不发 turn-stopping，
    // 旧插件的「生成回复中」回声会把 working 卡永远续下去。按宿主投影的硬账
    // （投影文件没了=会话已删除、turnBoundary 关了=回合已结束）结案。
    void reconcileGhostWorking();
    void scanLiveSessions();
    void applyLiveSessions(const QVector<LiveSessionHit> &hits);
    // B2：手机/桌面下发的应答件收件箱（会话 id → 待取 answer 数组）与清理。
    // session 非空只取该会话（bridge 系并发授权 hook 各自轮询，防互踩）。
    QString takeAnswerPending(const QString &exe, const QString &session);
    void ackAnswer(const QString &answerId, bool ok, const QString &error);
    void dropAnswerPendingForSession(const QString &sessionId);
    QString lanTranscript(const QString &id, int offset = 0, int limit = 50);
    // 手机「派发」页：按 Agent 枚举最近会话（项目/标题/更新时间 + 对应活卡），
    // 以及按 agent+session 直读聊天记录（不要求该会话有活卡）。
    QString lanSessionsJson();
    // 派发页手动移除/恢复 Agent（ui.hidden_dispatch_agents，存 exe 名）。
    // 已卸载的宿主会话记录还在、目录会一直列着——移除只藏目录展示，
    // 不动会话文件；agentRestore（可带 exe，缺省全量）找回。双端共用。
    QJsonObject dispatchAgentVisibility(const QJsonObject &action);
    QString lanSessionTranscript(const QString &agentExe,
                                 const QString &sessionId, int offset = 0,
                                 int limit = 50);
    // 任意会话派发（不依赖待办 id）：走同一 SessionDispatch 通道，
    // 返回拒绝原因；空串＝已受理。
    QString dispatchToSession(const QString &agentExe, const QString &sessionId,
                              const QString &project, const QString &text,
                              const QJsonObject &modelOverride = QJsonObject());
    // 上传/列表/下载共用的会话定位：meta={id?,session,project} → project +
    // sessionKey（sessionKey 已去分隔符，可直接拼路径）。返回 false＝定位不了。
    bool resolveInboxTarget(const QJsonObject &meta, QString *project,
                            QString *sessionKey) const;
    // 会话 inbox 目录绝对路径（项目相对优先，无项目退 AppData/uploads）。
    QString inboxDirFor(const QJsonObject &meta) const;
    // 手机传文件落盘：meta={id?,session,project,exe,filename,source?}。有 id 时
    // 按待办解析会话工作目录；没有（从派发页直接进会话）按 project/session 定位。
    // 存进 .agentrmc/inbox/<session>/，返回 PC 绝对路径供派发文本引用。
    QJsonObject lanUpload(const QJsonObject &meta, const QByteArray &data);
    // 流式上传（大文件不限大小）：① 给临时路径 ② 收满后收尾改名。
    QString lanUploadTarget(const QJsonObject &meta, const QString &filename);
    QJsonObject lanUploadCommit(const QJsonObject &meta, const QString &tmpPath,
                                const QString &filename);
    // 分片上传（并发 + 续传）：落盘内核在 core/ChunkUpload（按偏移直写 +
    // done 校验改名，可离线单测）。这里只做「定位目录 + 起名 + 写事件」。
    ChunkUpload chunks_;
    LanWebServer::ChunkInit lanChunkInit(const QJsonObject &meta,
                                         const QString &filename, qint64 size);
    QJsonObject lanChunkWrite(const QString &uploadId, int index,
                              const QByteArray &data);
    QJsonObject lanChunkDone(const QString &uploadId);
    void lanChunkAbort(const QString &uploadId);
    // 手机上翻「电脑文件」：列会话 inbox（默认 100 条、按时间倒序）。
    QString lanInboxList(const QJsonObject &meta);
    // 下载 inbox 里的一个文件：只认 basename + canonical 前缀校验，不许跳出 inbox。
    // 下载 inbox 里的一个文件：只认 basename + canonical 前缀校验，不许跳出 inbox。
    // 直接返回字节（不走 base64），100MB 的包才不会把内存放大三倍。
    LanWebServer::Download lanInboxFile(const QJsonObject &meta);
    // 失效链接兜底：正文给的路径被改名/移动时，在同目录找真实文件再下。
    LanWebServer::Download lanResolveFile(const QJsonObject &meta);
    // 磁盘文件 → Download（大文件只给路径，服务端流式发；.exe/.msi/.apk 包 zip）。
    LanWebServer::Download downloadFromDisk(const QFileInfo &fi);
    // 会话正文里提到的项目外产物（桌面/别处），按磁盘上的真实文件给。
    QJsonArray lanSessionMentionedArtifacts(const QString &exe,
                                            const QString &session);
    // 系统页「手机访问」卡片的状态：开关/监听/URL/配对/设备（配对码只给桌面）。
    QJsonObject lanState();
    // 懒创建 LAN 服务并接好 provider/持久化；开关与恢复启动都走这里。
    void ensureLanServer();
    void setLanEnabled(bool on);
    // 待办队列 JSON（/work-items 与外壳共用）：在存储的原始字段上补会话身份
    // ——DSH 卡从宿主投影缓存读标题（session_title）、空项目回填工作目录。
    // 只补显示，不落盘：标题是宿主异步生成的，落盘会把旧值钉死。
    QString workItemsJson();
    // 待办页头像的程序真实图标：正方形 PNG 缓存（圆形裁剪由页面 CSS 做），
    // 应用图标重建（webIconRev）时自动失效。
    QIcon agentAvatarIcon(const QString &agent);
    QByteArray agentAvatarPng(const QString &agent);
    // 只在手机 state 里给 work.items 挂 /m/agenticon 地址（不进桌面 webShellState、
    // 也不进共享的 workItemsJson）。桌面与手机都绝不往 JSON 塞图标 base64：
    // 128px PNG 的 data URL 会把 NavigateToString 首帧 HTML 撑超 WebView2 上限
    // （2026-01-01 实测桌面首帧停在 about:blank 白板）。
    void attachMobileWorkIcons(QJsonObject &work);
    // 外壳页的配色：把当前主题的 token 翻成 CSS 写法（含字号倍率）。
    QJsonObject webThemeJson();
    // 系统页显示就绪状态：Qt 标签/表格与外壳共用，文案只维护一遍。
    QJsonObject systemState();
    // 整窗外壳：顶栏 + 左栏两形态的状态，与 Qt 控件读同一份数据。
    QJsonObject voiceCardState();
    QJsonObject remoteCardState();
    QJsonObject leftShellState();
    void handleWebAction(const QJsonObject &action);
    // 应用页的编辑动作（添加/移除/隐藏/恢复/扫描/来源目录/选文件）：桌面外壳、
    // 手机 /m/action 共用这一处实现，返回值给手机当 /m/action 应答。
    QJsonObject handleAppAction(const QJsonObject &action);
    QString selectedWorkId() const;
    QJsonArray workersArray() const;
    QString workersJson() const;
    QString healthJson() const;
    void refreshHealth();
    void refreshSystemPage();
    void watchdogTick();
    int spoolPendingCount() const;
    int importSpool();
    void handleNotify(const QString &kind, const QString &title,
                      const QString &message, const QString &raise,
                      const QString &sessionId, const QString &project,
                      const QString &eventId, const QString &pluginVersion,
                      const QString &speech, const QString &reply,
                      bool noRaise, bool showBubble, bool replay);
    // POST /work-items/update 的处理：宿主 Agent 用 MCP 工具 pet_work_update
    // 主动汇报 progress / blocked / ready。progress 只落工单；blocked / ready
    // 是要人动手的，走和 hook 同一条提醒通道（气泡 + 语音）。
    QJsonObject reportWorkItem(const QJsonObject &payload);
    // 只喊人、不写工单：事件流一行 + 记宿主 + 气泡/语音/抢前台。
    // planChoice=「等选方案」类提醒；eventId（hook 的 tool_use_id）按弹窗去重，
    // 没有 id 的老宿主才退回按会话 180s 压。blocked 自带节流，传 planChoice=false。
    // noRaise（决策式授权 hook 的 "no_raise":true）= 出声但不抢前台。
    void announceWork(const QString &kind, const QString &title,
                      const QString &message, const QString &spoken,
                      const QString &raise, const QString &sessionId,
                      bool planChoice, const QString &eventId = QString(),
                      bool noRaise = false, int priority = 1,
                      bool showBubble = true);
    // 联动插件版本对账：{"bundled":内置版,"hosts":[每家 name/installed/loaded/
    // enabled/running/state],"bridges":[不走插件包的外部接入]}。loaded 是 hook
    // 报上来的「此刻真在跑的那版」，注册表只能说盘上装成哪版。需要动手的成因
    // 写进 problems，别压成一个词。
    QJsonObject pluginHealth(QStringList *problems) const;
    // 不走插件包的外部桥（OpenSquilla）：没有注册表可对账，只报装没装、进程在不在。
    // 别把它们塞进 Host 列表——那会让「读不出注册表」变成常驻故障。
    QJsonArray pluginBridges() const;
    void upgradePlugins();
    // 5 秒一拍：发现某家的已装版本在运行期间变过，就挂「等新版上报」标记。
    void trackPluginTransitions();
    void buildTray();
    void checkUpdates(bool manual);
    void onUpdateChecked(const UpdateInfo &info, bool manual);
    void showUpdateDialog(const UpdateInfo &info);
    void importDroppedModel(const QString &file);
    // 拖进来的既是模型包后缀也可能是主题包：先按 theme.json 认，认出来就换主题。
    void importDroppedTheme(const QString &file);
    void showDropHint(bool on);
    void updateTrayState();
    bool autoStartEnabled() const;
    void setAutoStart(bool on);
    void showGuide();
    // 一键接入：复制安装话术 + 各家装没装。新手引导的「联动插件」和系统页都走这里。
    void showAgentBridgeDialog();
    // 手机访问（Qt 回退页用）：开关 + 网址 + 配对码 + 设备吊销。
    // WebView2 外壳的系统页有同款卡片（带二维码），这里给纯文本配对码。
    void showLanDialog();
    // 直接跳到「使用引导 → 接入 AI Agent」那一节（弹窗里的「详细说明」）。
    void openPluginGuide();
    void toggleListening();
    void refreshVoiceKey();
    void updateListenUi();
    void registerVoiceHotkey();
    void unregisterVoiceHotkey();
    void showVoicePanel();
    void onEngineEvent(const QString &kind, const QString &name,
                       const QString &profile, const QString &detail, int vk);
    void onEngineRunning(bool running, const QString &message);
    void appendEvent(const QString &kind, const QString &name,
                     const QString &profile, const QString &detail, int vk);
    void clearLog();
    void refreshVoiceUi();
    void refreshRemoteCard();
    void applyRemoteMode(const QString &badge, const QSet<int> &keys, bool on);
    void openVoiceSettings();
    void openThemeDialog();
    void onVoiceState(const QString &state, const QString &detail);
    void onVoiceTranscribed(const QString &text, int costMs);
    // POST /command：宿主 Agent 调系统控制，与语音走同一套闸门。
    QJsonObject onBridgeCommand(const QJsonObject &body);
    // Agent 专用虚拟指针的 HTTP 动作：move / click / hide / show。
    QJsonObject onCursorAction(const QJsonObject &payload);
    // Agent 指针总开关（ui.agent_cursor，默认开）：关掉后 /cursor/* 一律 409，
    // 覆盖层也不画。系统页那颗开关与这里同一份判据。
    bool cursorEnabled() const;
    void setCursorEnabled(bool on);
    QJsonArray supportedDispatchExes() const;
    // 派发状态块（电脑外壳 / 手机页共用）：通知、草稿、能力清单 + 个人供应商
    // 模型目录（ZCode override 派发用）。两处必须同一份，别各写各的漂移。
    QJsonObject dispatchStateJson() const;
    // OpenSquilla 选模型目录（桥 POST /models 推来的账，2 分钟内新鲜才给）。
    QJsonArray osqModelsFresh() const;
    QJsonArray dshModelsFresh() const;
    // DSH「新建任务」目录（插件 POST /task/catalog 推来）：预设 / MCP / 工作区 /
    // 能力表。60s 没动静视为过期（插件掉线）；页面据此画新建任务面板。
    QJsonObject hostTaskCatalogFresh() const;
    // 宿主任务通道：入队 → 等插件回执（嵌套事件循环，最长按任务给）→ 回给页面。
    // 同步等待是因为调用方是 LAN /m/action 或桌面 WebView 的单次请求，要当场拿
    // 结果；LanWebServer 已处理嵌套循环里的连接回收（retired_）。
    QJsonObject runHostTask(const QJsonObject &action);
    void touchHostTaskCatalog(const QString &exe);
    // 目录的活性续命：宿主每 1.2~1.5s 轮询取件口时调用，把该 exe 的目录时刻刷新
    // 到「现在」。目录内容由推送更新，这里只解决「目录没变 → 桥不重推 → native
    // 按推送时刻判过期」的死锁（2026-11-21 用户报 OpenSquilla 菜单消失）。
    void touchModelCatalog(const QString &exe);
    QString itemIdForSession(const QString &sessionId) const;
    void setVoiceStatus(const QString &detail, const QString &color,
                        bool showTranscript);

    std::unique_ptr<ProfileStore> store_;
    std::unique_ptr<WorkItemStore> workItems_;
    QHash<QString, QByteArray> agentAvatarCache_;
    qint64 agentAvatarRevSeen_ = -1;
    // 第 3 批定向派发路由（Qoder 系 CLI 通道）；拒绝原因/草稿回显给外壳。
    SessionDispatch *dispatch_ = nullptr;
    // OpenSquilla 宿主侧真删队列（桥取件走网关 sessions.delete）。
    SessionDeleteQueue *sessionDeletes_ = nullptr;
    // 宿主任务通道（2026-12-20）：新建会话 / 列技能 / MCP 开关 / 列目录，
    // 由 DSH 的 agentrmc-bridge 插件在进程内调宿主服务执行。
    HostTasks *hostTasks_ = nullptr;
    QString dispatchNotice_;
    // 提示语义色（聊天页 composer 状态行用）：good=成功绿、bad=警示黄，
    // 空=中性。只在 dispatchNotice_ 赋文案处一起维护，随 state 的 noticeKind
    // 下发给桌面/手机两个外壳。
    QString dispatchNoticeKind_;
    QString dispatchNoticeId_;
    // 应答失败回执归属的请求 id：聊天页据此把原因写在**对应那张卡**上，而不是
    // 只在页顶飘一条 notice（长记录里滚到中间根本看不见，用户 2026-11-16 反馈）。
    QString dispatchNoticeRequest_;
    // 通知归属的宿主 exe：外壳据此决定要不要亮「重启 ZCode」按钮。
    QString dispatchNoticeExe_;
    QString dispatchDraftId_;
    QString dispatchDraftText_;
    // 在途插话正文（controlId → 正文）：控制失败时回填成草稿（停止没有正文）。
    QHash<QString, QString> controlTextById_;
    QHash<QString, QString> dispatchSessionById_;
    // 在途换模型件（modelId → 会话 id）：回执到了按它定位会话。
    QHash<QString, QString> modelSwitchById_;
    // ZCode 派发 turn 的回复正文（会话 id → 回复）：stop hook 落卡时若已知
    // 回复，直接用正文替代通用收尾文案。
    QHash<QString, QString> dispatchReplyBySession_;
    // B1：DSH 插件推送的会话当前待答请求（会话 id → requests 数组），聊天页只读
    // 展示。内存账，插件变化即推、定时重推；不落盘。
    QHash<QString, QJsonArray> pendingRequests_;
    // 启动时从磁盘读到的「等你处理」工单 id：这批卡是上一个进程留下的，请求账
    // 早没了。等确认插件在线后按它归档，本次运行新建的卡不进这个集合。
    QSet<QString> legacyAttentionIds_;
    // 插件活性起点（exe 小写 → 首次来轮询应答件的时刻）：/request-answer/pending
    // 每 1.2s 一拍，与「有没有待答请求」无关，是唯一可靠的在线读数。
    QHash<QString, QDateTime> pluginAliveSince_;
    // B2：插件推送心跳（exe 小写 → 最近一次 /requests 推送时刻）。15s 内到过账
    // 视为插件在线，聊天页的提问卡才给点选应答。
    QHash<QString, QDateTime> pluginSeenAt_;
    // OpenSquilla 外部桥推来的可切换模型目录（[{providerId,name,models}]）
    // 与最后一次推送时刻。网关的 models.list 只有桥能读（要 operator 连接），
    // native 不自己连网关；聊天页/手机页的「选模型」据此给 OpenSquilla 列目录。
    QJsonArray osqModels_;
    QDateTime osqModelsAt_;
    // DSH 插件推来的可切换模型目录（同形，另带每个模型的 details：
    // {name, efforts:[{id,name}], defaultEffort}）。DSH 的目录只有插件能读
    // （ctx.llm；Web 服务的 /api 要进程内 token，native 直连 401）。
    QJsonArray dshModels_;
    QDateTime dshModelsAt_;
    // DSH 插件推的「新建任务」目录（预设 / MCP / 工作区 / 能力表）与推送时刻。
    QJsonObject dshTaskCatalog_;
    QDateTime dshTaskCatalogAt_;
    // 在途宿主任务（task_id → action 里的 exe 等无需留痕，HostTasks 自己记）。
    // 插件上报的活会话账（2026-11-20）：exe(小写) → 这个宿主进程里打开的会话 +
    // 正在跑的会话 + 上报时间。派发页据此把「没打开」的会话标出来，聊天页据此
    // 把发送键切成「停止」、有正文时改走插话。内存账不落盘；超过 15s 没再上报
    // 视为过期（宿主关了 / 插件没加载），过期时一律不做判断，保持旧行为。
    struct LiveAgents {
        QString exe;  // 上报时的映像名原文（页面按它查，大小写照 payload）
        QSet<QString> open;
        QSet<QString> running;
        QDateTime at;
    };
    QHash<QString, LiveAgents> liveAgents_;
    // 派发前的活会话预检：空串＝放行；非空＝拒绝原因（账过期/不认识这个宿主时放行）。
    QString liveGuard(const QString &agentExe, const QString &sessionId) const;
    // 这条会话此刻是不是正在跑（聊天页据此决定发送/停止/插话）。
    bool liveRunning(const QString &sessionId) const;
    // B2：手机/桌面下发的应答件（answer_id → {sessionId,kind,id,answers,outcome,exe}）。
    // 插件 1.2s 轮询取件 → 远程面/Web UI 应答 → ack 落账。内存账，超时未取作废。
    struct PendingAnswer {
        QString workItemId;  // 「等你处理」那张工单：ack 后要把它翻回「进行中」
        QString sessionId;
        QString kind;       // question / approval
        QString id;         // callId / approvalId
        QJsonArray answers; // question 的回答批次
        QString outcome;    // approval 的结果（暂不启用）
        QString exe;
        QDateTime enqueuedAt;
        bool handed = false;  // 已下发给插件，等 ack
    };
    QHash<QString, PendingAnswer> pendingAnswers_;
    // 右半区默认交给 WebView2 渲染（AGENTRMC_WORKWEB=0 或运行库缺失时回退 Qt 页签）。
    WorkWebView *workWeb_ = nullptr;
    // 外壳版事件流：Qt 侧 logList_ 只有合成好的文本，这里多存一份 kind，
    // 页面按 kind 上色。和 logList_ 同生命周期——内存账，清空/重启即没。
    QJsonArray webEvents_;
    // 语音命令与 HTTP /command 共用这一份系统控制执行器。
    std::unique_ptr<WinSystemControl> system_;
    // pet_work_update 的播报节流：Agent 可能连着报几次 blocked，别喊成一串。
    // key = session_id（没有就用宿主名）；值 = 上次真的喊出去的时间。
    QHash<QString, QDateTime> attentionAnnounced_;
    // Agent 已经替 hook 报过 ready 并念过了：紧接着到的 stop 不再念第二遍。
    QHash<QString, QDateTime> readyAnnounced_;
    // 已经喊过的「等选方案」弹窗（key = tool_use_id）。同一弹窗的两条信号只喊
    // 一次；不同弹窗（同会话连问两道题）各喊各的——按会话压会把第二题吞掉。
    QHash<QString, QDateTime> announcedPlanIds_;
    // MCP 报 blocked 并已喊过的时间：晚到的 question hook 回声只压一次。
    QHash<QString, QDateTime> blockedAnnounced_;
    InputEngine *engine_ = nullptr;
    KeymapPage *keymapPage_ = nullptr;
    AppPage *appPage_ = nullptr;
    QTabWidget *tabs_ = nullptr;
    // 整窗外壳启用时这两块 Qt  chrome 藏起来（控件仍活着当状态机），画面全由 web 画。
    QWidget *headerBar_ = nullptr;
    QWidget *leftBody_ = nullptr;
    QListWidget *workList_ = nullptr;
    QLabel *workCount_ = nullptr;
    QWidget *workEmptyBox_ = nullptr;
    QLabel *workEmpty_ = nullptr;
    QLabel *workHint_ = nullptr;
    QComboBox *workFilter_ = nullptr;
    QComboBox *workStageFilter_ = nullptr;
    QComboBox *workSort_ = nullptr;
    QPushButton *workReset_ = nullptr;
    QLabel *workHealth_ = nullptr;
    QPushButton *workRaise_ = nullptr;
    QPushButton *workDone_ = nullptr;
    QLabel *sysBridge_ = nullptr;
    QLabel *sysUptime_ = nullptr;
    QLabel *sysSpool_ = nullptr;
    QLabel *sysLast_ = nullptr;
    QLabel *sysProblems_ = nullptr;
    QTableWidget *sysWorkers_ = nullptr;
    QLabel *sysPlugin_ = nullptr;
    QPushButton *pluginUpgrade_ = nullptr;
    // 「使用引导」页里的「接入 AI Agent」那一节：新手引导点了「联动插件」直接滚过去。
    QScrollArea *guideScroll_ = nullptr;
    QWidget *guideAgentSection_ = nullptr;
    QLabel *statusDot_ = nullptr;
    QLabel *statusText_ = nullptr;
    WaveformButton *voiceKey_ = nullptr;
    // 标题栏最大化/还原图标：随窗口态在 □ / ❐ 之间切。
    QToolButton *maximizeBtn_ = nullptr;
    bool voiceRecording_ = false;
    QTimer *voiceLevelTimer_ = nullptr;
    QPushButton *updateButton_ = nullptr;
    QListWidget *logList_ = nullptr;
    QLabel *logCount_ = nullptr;
    QLabel *logEmpty_ = nullptr;
    VoiceController *voice_ = nullptr;
    QComboBox *voiceBackend_ = nullptr;
    QLabel *voiceState_ = nullptr;
    QLabel *voiceFoot_ = nullptr;
    // 宿主署名 → 它最近一次报上来的插件版本，也就是此刻真在跑的那一版。
    // 注册表只能说盘上装成哪版：宿主不重启，盘上是新版、内存里还是旧代码。
    QHash<QString, QString> pluginLoaded_;
    // 宿主署名 → 最近一次收到它 hook 的时刻。宿主开着却一条都没报过，和「报了旧版」
    // 是两种坏法：官方安装器会删掉上一版缓存目录，已开着的会话里 hook 路径直接失效，
    // 提醒是静默断掉而不是念出旧版本号，只有这个时间戳能把它分出来。
    QHash<QString, QDateTime> pluginLastReport_;
    // 注册表版本在运行期间换过、但这家还没用新版报过 hook → 挂起标记。
    // 收到任何一条 hook/MCP 上报就清掉，不靠超时猜。
    QHash<QString, bool> pluginAwaitingReport_;
    QHash<QString, QString> pluginSeenInstalled_;
    QString lastTranscript_;
    QString voiceDraftTarget_;
    RemotePanel *remotePanel_ = nullptr;
    Toast *toast_ = nullptr;
    QLabel *remoteBadge_ = nullptr;
    QLabel *remoteDot_ = nullptr;
    QLabel *remoteState_ = nullptr;
    QSystemTrayIcon *tray_ = nullptr;
    AgentBridge *bridge_ = nullptr;
    bool bridgeRequested_ = false;
    // 局域网手机遥控口（默认关闭，系统页显式打开）；与桥双端口双信任区。
    LanWebServer *lan_ = nullptr;
    // 聊天页当前打开的待办 id（空＝没开）；读取缓存在 SessionTranscript 内部。
    QString chatItemId_;
    QTimer *healthTimer_ = nullptr;
    QTimer *liveScanTimer_ = nullptr;
    bool liveScanBusy_ = false;
    QString spoolPath_;
    QDateTime startedAt_;
    QDateTime lastEventAt_;
    GuideDialog *guide_ = nullptr;
    AgentBridgeDialog *agentDialog_ = nullptr;
    VoiceWindow *voiceWindow_ = nullptr;
    VoiceWindow *embeddedVoice_ = nullptr;
    QStackedWidget *leftStack_ = nullptr;
    QWidget *voiceCard_ = nullptr;
    DispatchPicker *cardPicker_ = nullptr;
    VoicePet *voicePet_ = nullptr;
    // Agent 专用虚拟指针：所有接入本桥的 Agent 共用一根，动作不动系统光标。
    CursorOverlay *cursor_ = nullptr;
    QLabel *dropHint_ = nullptr;
    QAction *showAction_ = nullptr;
    QAction *listenAction_ = nullptr;
    QAction *petAction_ = nullptr;
    QAction *autoStartAction_ = nullptr;
    QString sceneName_;
    bool trayHintShown_ = false;
    bool quitting_ = false;
    bool updating_ = false;
    bool voiceHotkeyRegistered_ = false;
};
