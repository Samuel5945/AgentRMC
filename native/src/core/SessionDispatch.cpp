#include "core/SessionDispatch.h"

#include "core/HostTitles.h"
#include "core/UiDispatch.h"
#include "core/ZcodeDispatch.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QUuid>

namespace {

constexpr qint64 kActivityGuardMs = 10000;
constexpr qint64 kReceiptTimeoutMs = 120000;
// 插件通道的取件窗口：插件 ~1.5s 轮询一次，60s 没来取 = DSH 没开或插件过旧。
// followup 是同步落账，ack 不该慢——慢了就是通道死了，不用等 LLM 的节奏。
// 插件通道等取件的窗口。原来 60s：宿主半死（进程在、插件没加载）时用户要
// 干等一分钟才知道失败。25s 足够覆盖冷启动（DSH 实测 1s 起进程 + 几秒
// 加载插件），也让人更快得到「重启宿主」这个提示（2026-11-19）。
constexpr qint64 kPluginAckTimeoutMs = 25000;
// 会话控制（停止/插话）的取件+回执窗口。停止是「要立刻见效」的动作：插件
// 1.5s 轮询，正常 1~2 秒就该有 ack；10s 还没有＝宿主没开/插件没加载，直接
// 告诉人，别让人盯着按钮猜自己点没点上。
constexpr qint64 kControlTimeoutMs = 10000;
// 会话级换模型（2026-11-21）的取件+回执窗口。比停止慢一档：插件可能要先校验
// 目录（llm.listModels 是异步的），冷会话还要拿 writer。
constexpr qint64 kModelSwitchTimeoutMs = 20000;

}  // namespace

SessionDispatch::SessionDispatch(QObject *parent) : QObject(parent) {
    timer_ = new QTimer(this);
    timer_->setInterval(1000);
    connect(timer_, &QTimer::timeout, this, &SessionDispatch::poll);
    ui_ = new UiDispatch(this);
    connect(ui_, &UiDispatch::sent, this, [this](const QString &) {
        // 焦点依赖段结束：放行下一条 UI 派发；回执继续由 poll 盯。
        uiBusy_ = false;
    });
    const auto uiFail = [this](const QString &dispatchId, const QString &reason) {
        uiBusy_ = false;
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->dispatchId == dispatchId) {
                if (it->process != nullptr) {
                    it->process->deleteLater();
                }
                pending_.erase(it);
                break;
            }
        }
        emit failed(dispatchId, reason);
    };
    connect(ui_, &UiDispatch::failed, this, uiFail);
    connect(ui_, &UiDispatch::proofFailed, this, uiFail);
}

QString SessionDispatch::configHomeFor(const QString &agentExe) {
    // 会话库位置（找目标+回执）。Qoder 系留空＝通道休眠：CLI --resume 实测
    // 送达+回执但用户 2026-11-07 否决（桌面端毫无反应，人回不去），等桌面
    // 可见方案探明再启用；WorkBuddy 系走 UiDispatch 桌面可见通道。
    if (agentExe.compare(QStringLiteral("WorkBuddy.exe"), Qt::CaseInsensitive) == 0) {
        return QDir::homePath() + QStringLiteral("/.workbuddy");
    }
    if (agentExe.compare(QStringLiteral("WorkBuddyAI.exe"), Qt::CaseInsensitive) == 0) {
        return QDir::homePath() + QStringLiteral("/.workbuddy-ai");
    }
    return QString();
}

QString SessionDispatch::cliPathFor(const QString &configHome) {
    if (configHome.endsWith(QStringLiteral("/.qoder-cn"))) {
        return configHome + QStringLiteral("/bin/qoderclicn/qoderclicn.exe");
    }
    return configHome + QStringLiteral("/bin/qodercli/qodercli.exe");
}

bool SessionDispatch::supportsPluginChannel(const QString &agentExe) {
    // DSH 桌面装的 agentrmc-bridge Host 插件在 DSH 进程里，通过 AgentBridge
    // 轮询取件。2026-11-07 探针全链活体验收：followup 注入 / 回执 / 零泄漏。
    // OpenSquilla 走同款通道：技能目录里的 pet-bridge 轮询取件 → 网关
    // sessions.send 注入（durable admission）→ ack 回执。2026-11-08 探针
    // 全链活体验收：受理 turn_id / SQLite 读回 / 全库零泄漏。
    // 这里只收「派发走桥插件取件」的宿主：ZCode 不在此列——它的派发走
    // supportsZcodeChannel（自带 app-server 协议），2026-11-18 修复：曾把
    // ZCode.exe 加进这条，dispatch() 插件分支在前，ZCode 派发被 DSH 的
    // session-<uuid> 格式哨兵拦成「归属可疑，未发」。ZCode 的卡片代答
    // （决策式 PermissionRequest，2026-11-15 真机探针三路全通）范围在
    // supportsInlineAnswer，与派发通道无关。
    return agentExe.compare(QStringLiteral("DeepSeek Harness.exe"),
                            Qt::CaseInsensitive) == 0 ||
           agentExe.compare(QStringLiteral("OpenSquilla.exe"),
                            Qt::CaseInsensitive) == 0;
}

bool SessionDispatch::supportsInlineAnswer(const QString &agentExe) {
    // 判据：插件的 PermissionRequest hook 会来轮询 /request-answer/pending
    // 取应答件。DSH / OpenSquilla 走进程内或技能桥；ZCode 与 WorkBuddy 走
    // bridge 系 hook 的决策式代答（approval-inline / approval-inline-<exe>）。
    // WorkBuddy 的卡片以前能弹、点了却被 enqueueAnswer 拒在
    // supportsPluginChannel 上（那条还不含它），看着像「点了没反应」。
    if (agentExe.compare(QStringLiteral("WorkBuddy.exe"),
                         Qt::CaseInsensitive) == 0 ||
        agentExe.compare(QStringLiteral("WorkBuddyAI.exe"),
                         Qt::CaseInsensitive) == 0) {
        return true;
    }
    // ZCode 的代答：外挂 hook 决策式 PermissionRequest（2026-11-15 真机探针
    // 三路全通：allow 不弹窗 / deny 直达工具层 / 超时回落弹窗）；approval-inline
    // 开关文件控制，默认关。派发不走这条——见 supportsPluginChannel 注释。
    if (agentExe.compare(QStringLiteral("ZCode.exe"), Qt::CaseInsensitive) == 0) {
        return true;
    }
    return supportsPluginChannel(agentExe);
}

bool SessionDispatch::supportsZcodeChannel(const QString &agentExe) {
    return ZcodeDispatch::supports(agentExe);
}

bool SessionDispatch::userTextOf(const QByteArray &line, QString *text) {
    const QJsonObject obj = QJsonDocument::fromJson(line).object();
    const QString type = obj.value(QStringLiteral("type")).toString();
    const QJsonObject msg = obj.value(QStringLiteral("message")).toObject();
    // Qoder 系记 type=user、role/content 在 message 里；WorkBuddy 系记
    // type=message、role/content 在顶层，正文 part 叫 input_text。
    const QString role = msg.value(QStringLiteral("role")).toString().isEmpty()
                             ? obj.value(QStringLiteral("role")).toString()
                             : msg.value(QStringLiteral("role")).toString();
    const bool isUser = type == QStringLiteral("user") ||
                        (type == QStringLiteral("message") &&
                         role == QStringLiteral("user"));
    if (!isUser) {
        return false;
    }
    QJsonValue content = msg.value(QStringLiteral("content"));
    if (content.isUndefined() || content.isNull()) {
        content = obj.value(QStringLiteral("content"));
    }
    if (content.isString()) {
        *text = content.toString();
        return true;
    }
    if (content.isArray()) {
        QString joined;
        for (const QJsonValue &part : content.toArray()) {
            const QJsonObject o = part.toObject();
            const QString pt = o.value(QStringLiteral("type")).toString();
            if (pt == QStringLiteral("text") || pt == QStringLiteral("input_text")) {
                joined += o.value(QStringLiteral("text")).toString();
            }
        }
        *text = joined;
        return true;
    }
    return false;
}

QString SessionDispatch::lastReply(const QString &configHome,
                                   const QString &sessionId, int maxChars) {
    QString path, cwd;
    if (!findSession(configHome, sessionId, &path, &cwd)) {
        return QString();
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QString();
    }
    QString last;
    while (!f.atEnd()) {
        const QByteArray line = f.readLine();
        const QJsonObject obj = QJsonDocument::fromJson(line).object();
        const QString type = obj.value(QStringLiteral("type")).toString();
        const QJsonObject msg = obj.value(QStringLiteral("message")).toObject();
        const QString role = msg.value(QStringLiteral("role")).toString().isEmpty()
                                 ? obj.value(QStringLiteral("role")).toString()
                                 : msg.value(QStringLiteral("role")).toString();
        const bool isAssistant =
            type == QStringLiteral("assistant") ||
            (type == QStringLiteral("message") && role == QStringLiteral("assistant"));
        if (!isAssistant) {
            continue;
        }
        QJsonValue content = msg.value(QStringLiteral("content"));
        if (content.isUndefined() || content.isNull()) {
            content = obj.value(QStringLiteral("content"));
        }
        QString joined;
        if (content.isString()) {
            joined = content.toString();
        } else if (content.isArray()) {
            for (const QJsonValue &part : content.toArray()) {
                const QJsonObject o = part.toObject();
                const QString pt = o.value(QStringLiteral("type")).toString();
                if (pt == QStringLiteral("text") || pt == QStringLiteral("input_text") ||
                    pt == QStringLiteral("output_text")) {
                    joined += o.value(QStringLiteral("text")).toString();
                }
            }
        }
        static const QRegularExpression reminder(
            QStringLiteral("<system-reminder[\\s\\S]*?</system-reminder>"));
        static const QRegularExpression queryTag(QStringLiteral("</?user_query>"));
        joined.remove(reminder);
        joined.remove(queryTag);
        joined = joined.simplified();
        if (!joined.isEmpty()) {
            last = joined;
        }
    }
    if (last.size() > maxChars) {
        last = last.left(maxChars) + QStringLiteral("…");
    }
    return last;
}

bool SessionDispatch::findSession(const QString &configHome,
                                  const QString &sessionId, QString *path,
                                  QString *cwd, QString *title,
                                  QString *altTitle, QStringList *hints) {
    QDir projects(configHome + QStringLiteral("/projects"));
    const QStringList slugs = projects.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &slug : slugs) {
        const QString file = projects.filePath(slug + QLatin1Char('/') + sessionId +
                                               QStringLiteral(".jsonl"));
        if (!QFileInfo::exists(file)) {
            continue;
        }
        QFile f(file);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            continue;
        }
        // 自报身份才算数：记录里的 sessionId 必须等于目标 id。
        // 头部 workspace-directories / runtime-config 有 id 没 cwd，必须继续
        // 扫到带 cwd 的记录（实测停在第一条会让 CLI 继承错误 cwd 报 rc=42）。
        bool found = false;
        QString firstUser, aiTitle;
        for (int i = 0; i < 200 && !f.atEnd(); ++i) {
            const QByteArray line = f.readLine();
            const QJsonObject obj = QJsonDocument::fromJson(line).object();
            if (obj.value(QStringLiteral("sessionId")).toString() != sessionId) {
                continue;
            }
            found = true;
            *path = file;
            const QString type = obj.value(QStringLiteral("type")).toString();
            if (cwd->isEmpty()) {
                *cwd = obj.value(QStringLiteral("cwd")).toString();
            }
            if (cwd->isEmpty() && type == QStringLiteral("workspace-directories")) {
                const QJsonArray dirs =
                    obj.value(QStringLiteral("directories")).toArray();
                if (!dirs.isEmpty()) {
                    *cwd = dirs.first().toString();
                }
            }
            if (type == QStringLiteral("ai-title")) {
                aiTitle = obj.value(QStringLiteral("aiTitle")).toString();
            } else if (firstUser.isEmpty()) {
                // userTextOf 认两种记法；WorkBuddy 正文前带 system-reminder
                // 包装，桌面标题/气泡显示的是剥掉包装后的正文。
                QString raw;
                if (userTextOf(line, &raw)) {
                    static const QRegularExpression reminder(
                        QStringLiteral("<system-reminder[\\s\\S]*?</system-reminder>"));
                    static const QRegularExpression queryTag(
                        QStringLiteral("</?user_query>"));
                    raw.remove(reminder);
                    raw.remove(queryTag);
                    firstUser = raw.trimmed();
                }
            }
        }
        if (found && !cwd->isEmpty()) {
            const QString jsonlTitle = aiTitle.isEmpty() ? firstUser : aiTitle;
            // 宿主当前标题（custom_title 优先，其次宿主自动标题）就是侧栏那一行。
            // 宿主库在的时候不能再把旧 aiTitle / 首句当候选：旧 aiTitle 可能
            // 现在属于另一条会话（本机实测一条会话的旧 aiTitle 同时是另一条的
            // 现名），按旧名点行就会点错会话。只在宿主库读不到时才退回 jsonl。
            const QString live = HostTitles::current(configHome, sessionId);
            if (title != nullptr) {
                *title = live.isEmpty() ? jsonlTitle : live;
            }
            if (altTitle != nullptr) {
                *altTitle = live.isEmpty() && !aiTitle.isEmpty() ? firstUser
                                                                : QString();
            }
            if (hints != nullptr) {
                hints->clear();
                if (!live.isEmpty()) {
                    hints->append(live);
                } else {
                    if (!jsonlTitle.isEmpty()) {
                        hints->append(jsonlTitle);
                    }
                    if (!firstUser.isEmpty() && !hints->contains(firstUser)) {
                        hints->append(firstUser);
                    }
                }
            }
            return true;
        }
        if (found) {
            // 有身份没工作目录：证明不了该在哪个项目里操作，不发。
            path->clear();
            cwd->clear();
        }
        return false;
    }
    return false;
}

bool SessionDispatch::dispatch(const QString &agentExe, const QString &sessionId,
                               const QString &project, const QString &text,
                               QString *reason, QString *dispatchIdOut,
                               const QJsonObject &modelOverride) {
    const auto refuse = [reason](const QString &why) {
        *reason = why;
        return false;
    };
    if (sessionId.trimmed().isEmpty()) {
        return refuse(QStringLiteral("待办未关联会话，不能定向派发"));
    }
    if (supportsPluginChannel(agentExe)) {
        // 会话库 native 读不了（DSH zstd 多帧 / OpenSquilla SQLite）；归属
        // 证明在桥/插件侧做（活表命中才注入，拒绝带原因走 ack）。native 只
        // 做格式哨兵：DSH 的 agent.id 是盘上 session-<uuid> 目录名；
        // OpenSquilla 的会话 key 形如 agent:main:webchat:<id>。
        const bool osq = agentExe.compare(QStringLiteral("OpenSquilla.exe"),
                                          Qt::CaseInsensitive) == 0;
        if (osq && !sessionId.startsWith(QStringLiteral("agent:"))) {
            return refuse(QStringLiteral(
                "OpenSquilla 会话 key 应为 agent:<agent>:<channel>:<id>，"
                "这张卡的归属可疑，未发"));
        }
        if (!osq && !sessionId.startsWith(QStringLiteral("session-"))) {
            return refuse(
                QStringLiteral("DSH 会话 id 应为 session-<uuid>，这张卡的归属可疑，未发"));
        }
        // OpenSquilla 的选模型：native 不连网关，目录读数来自桥推的 /models
        // 账（osqModelsProvider）。账本没推来（桥旧版/没连上）时不拦——
        // 桥侧取件后拿网关目录反查，查不到会拒带原因；账本有就要命中，
        // 拦在派发口比等桥拒回来早一步给用户准信。
        if (osq && !modelOverride.isEmpty() && osqModelsProvider_) {
            const QJsonArray cat = osqModelsProvider_();
            const QString mid =
                modelOverride.value(QStringLiteral("modelId")).toString().trimmed();
            bool hit = mid.isEmpty();
            for (const QJsonValue &v : cat) {
                const QJsonArray ms = v.toObject().value(QStringLiteral("models")).toArray();
                for (const QJsonValue &m : ms) {
                    if (m.toString() == mid) { hit = true; break; }
                }
                if (hit) break;
            }
            if (!hit) {
                return refuse(QStringLiteral("所选模型 %1 不在 OpenSquilla 目录（桥未推/已下线），未发").arg(mid));
            }
        }
        // DSH 的选模型（2026-11-21）：目录来自插件推的 /models（dshModelsProvider）。
        // 以前这里只给 osq 存 override，DSH 的 override 被静默丢掉——页面选了
        // 模型、派发照发、模型没换，用户看不出发生了什么。现在同款预检 + 同款
        // 下发，插件侧「先切后注入」（见插件 dispatch 分支）。
        if (!osq && !modelOverride.isEmpty()) {
            const QString pid =
                modelOverride.value(QStringLiteral("providerId")).toString().trimmed();
            const QString mid =
                modelOverride.value(QStringLiteral("modelId")).toString().trimmed();
            if (pid.isEmpty() || mid.isEmpty()) {
                return refuse(QStringLiteral(
                    "派发模型选择不完整（缺 providerId 或 modelId），未发"));
            }
            if (dshModelsProvider_) {
                const QJsonArray cat = dshModelsProvider_();
                bool hit = cat.isEmpty();  // 目录没推来就不拦，插件侧会拒并带原因
                for (const QJsonValue &v : cat) {
                    const QJsonObject group = v.toObject();
                    if (group.value(QStringLiteral("providerId")).toString() != pid) {
                        continue;
                    }
                    for (const QJsonValue &m :
                         group.value(QStringLiteral("models")).toArray()) {
                        if (m.toString() == mid) {
                            hit = true;
                            break;
                        }
                    }
                    if (hit) {
                        break;
                    }
                }
                if (!hit) {
                    return refuse(QStringLiteral(
                        "所选模型 %1 不在 %2 的 DSH 目录（插件未推/已下线），未发")
                                      .arg(mid, pid));
                }
            }
        }
        if (pending_.contains(sessionId)) {
            return refuse(QStringLiteral("该会话已有派发在途，等回执后再派"));
        }
        Pending p;
        p.dispatchId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        p.agentExe = agentExe;
        p.sessionId = sessionId;
        p.project = project;
        p.text = text;
        p.channel = Channel::Plugin;
        // 两个插件通道宿主都带 override：OpenSquilla 由桥 patch 会话，
        // DSH 由插件先 agent.model.select 再 followup。
        p.modelOverride = modelOverride;
        p.clock.start();
        if (dispatchIdOut != nullptr) {
            *dispatchIdOut = p.dispatchId;
        }
        pending_.insert(sessionId, p);
        if (!timer_->isActive()) {
            timer_->start();
        }
        return true;
    }
    if (supportsZcodeChannel(agentExe)) {
        // ZCode 通道：会话索引是共享 SQLite（只读），投递走自带 app-server 协议。
        // 模型规则（2026-11-18 探针定案）：外部实例注册表只有内置模板 + 个人
        // 供应商（API key 在 provider_config.json 内联，CLI 自己读）；账号套餐
        // 模型只活在桌面登录态里，不 override 就拒——选个人供应商模型可派，
        // send 会把 override 写进会话库，turn 终态后由 ZcodeDispatch 恢复原值。
        QString directory;
        QJsonObject model;
        qint64 timeUpdated = 0;
        if (!ZcodeDispatch::sessionRecord(sessionId, &directory, &model,
                                          &timeUpdated)) {
            return refuse(
                QStringLiteral("目标会话不在 ZCode 会话库，证明不了归属，未发"));
        }
        if (pending_.contains(sessionId)) {
            return refuse(QStringLiteral("该会话已有派发在途，等回执后再派"));
        }
        // 模型门：override 合法性先验（不信任页面传值），再按会话当前模型
        // 决定放行还是拒绝。reasoningLevel 保留会话原值，UI 不另设档位。
        QJsonObject sendSelection;
        QJsonObject restoreSelection;
        if (!modelOverride.isEmpty()) {
            const QString pid = modelOverride.value(QStringLiteral("providerId"))
                                    .toString()
                                    .trimmed();
            const QString mid = modelOverride.value(QStringLiteral("modelId"))
                                    .toString()
                                    .trimmed();
            if (pid.isEmpty() || mid.isEmpty()) {
                return refuse(QStringLiteral(
                    "派发模型选择不完整（缺 providerId 或 modelId），未发"));
            }
            if (!ZcodeDispatch::personalModelAllowed(pid, mid)) {
                return refuse(QStringLiteral(
                    "所选模型不在个人供应商清单（v2/provider_config.json），"
                    "未发"));
            }
            QJsonObject options = model.value(QStringLiteral("options")).toObject();
            if (!modelOverride.value(QStringLiteral("options")).toObject().isEmpty()) {
                options = modelOverride.value(QStringLiteral("options")).toObject();
            }
            sendSelection = QJsonObject{
                {QStringLiteral("providerId"), pid},
                {QStringLiteral("modelId"), mid}};
            if (!options.isEmpty()) {
                sendSelection.insert(QStringLiteral("options"), options);
            }
            restoreSelection = model;
        } else {
            sendSelection = model;
        }
        if (sendSelection.isEmpty()) {
            return refuse(QStringLiteral("读不到该会话当前模型，拒绝盲发"));
        }
        if (sendSelection.value(QStringLiteral("providerId"))
                .toString()
                .startsWith(QStringLiteral("account:"))) {
            return refuse(
                QStringLiteral("该会话用账号套餐模型，外部实例注册表拿不到"
                               "（凭据在桌面登录态，不破解）；在派发输入行选"
                               "一个个人供应商模型再派"));
        }
        const qint64 idle = timeUpdated > 0
                                ? QDateTime::currentMSecsSinceEpoch() - timeUpdated
                                : -1;
        if (idle >= 0 && idle < kActivityGuardMs) {
            return refuse(QStringLiteral("目标会话 %1 秒内仍有写入，可能正在跑，稍后再派")
                              .arg(kActivityGuardMs / 1000));
        }
        const QString zexe = ZcodeDispatch::zcodeExeFromRegistry();
        if (zexe.isEmpty()) {
            return refuse(QStringLiteral("找不到 ZCode 桌面端（注册表无 zcode 协议）"));
        }
        const QString cjs = ZcodeDispatch::cjsPathFor(zexe);
        if (!QFileInfo::exists(cjs)) {
            return refuse(QStringLiteral("找不到 ZCode 的 app-server 入口：%1").arg(cjs));
        }

        Pending p;
        p.dispatchId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        p.agentExe = agentExe;
        p.sessionId = sessionId;
        p.project = project;
        p.text = text;
        p.channel = Channel::Zcode;
        p.clock.start();
        if (dispatchIdOut != nullptr) {
            *dispatchIdOut = p.dispatchId;
        }
        pending_.insert(sessionId, p);
        if (!timer_->isActive()) {
            timer_->start();
        }
        auto *z = new ZcodeDispatch(this);
        zcodeJobs_.append(z);
        connect(z, &QObject::destroyed, this,
                [this, z] { zcodeJobs_.removeAll(z); });
        ZcodeDispatch::Job job;
        job.dispatchId = p.dispatchId;
        job.sessionId = sessionId;
        job.text = text;
        job.modelSelection = sendSelection;
        job.restoreSelection = restoreSelection;
        job.zcodeExe = zexe;
        connect(z, &ZcodeDispatch::sent, this,
                [this, sid = sessionId](const QString &id) {
                    auto it = pending_.find(sid);
                    if (it == pending_.end()) {
                        return;
                    }
                    const Pending done = it.value();
                    pending_.erase(it);
                    emit receipt(id, done.agentExe, done.sessionId, done.project,
                                 done.text);
                });
        connect(z, &ZcodeDispatch::failed, this,
                [this, sid = sessionId](const QString &id, const QString &why) {
                    pending_.remove(sid);
                    emit failed(id, why);
                });
        connect(z, &ZcodeDispatch::turnFinished, this,
                [this, exe = agentExe, sid = sessionId, proj = project](
                    const QString &id, const QString &reply) {
                    emit zcodeTurnFinished(id, exe, sid, proj, reply);
                });
        connect(z, &ZcodeDispatch::interactionSkipped, this,
                [this, exe = agentExe, sid = sessionId, proj = project](
                    const QString &id, const QString &what) {
                    emit zcodeInteractionSkipped(id, exe, sid, proj, what);
                });
        z->start(job);
        return true;
    }

    const QString home = configHomeFor(agentExe);
    if (home.isEmpty()) {
        return refuse(QStringLiteral(
            "该宿主未接定向派发（当前仅 WorkBuddy 系 / DSH / ZCode / OpenSquilla）"));
    }
    QString path, cwd, title, altTitle;
    QStringList hints;
    if (!findSession(home, sessionId, &path, &cwd, &title, &altTitle, &hints)) {
        return refuse(QStringLiteral("目标会话不在该宿主会话库，证明不了归属，未发"));
    }
    if (pending_.contains(sessionId)) {
        return refuse(QStringLiteral("该会话已有派发在途，等回执后再派"));
    }
    const qint64 idle = QFileInfo(path).lastModified().msecsTo(
        QDateTime::currentDateTime());
    if (idle < kActivityGuardMs) {
        return refuse(QStringLiteral("目标会话 %1 秒内仍有写入，可能正在跑，稍后再派")
                          .arg(kActivityGuardMs / 1000));
    }

    Pending p;
    p.dispatchId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    p.agentExe = agentExe;
    p.sessionId = sessionId;
    p.project = project;
    p.text = text;
    p.path = path;
    p.offset = QFileInfo(path).size();
    p.clock.start();
    if (dispatchIdOut != nullptr) {
        *dispatchIdOut = p.dispatchId;
    }

    if (UiDispatch::supports(agentExe)) {
        if (uiBusy_ || ui_->busy()) {
            return refuse(QStringLiteral("已有 UI 派发在途（依赖前台，全局串行）"));
        }
        uiBusy_ = true;
        p.channel = Channel::Ui;
        pending_.insert(sessionId, p);
        if (!timer_->isActive()) {
            timer_->start();
        }
        UiDispatch::Job job;
        job.dispatchId = p.dispatchId;
        job.exe = agentExe;
        job.sessionId = sessionId;
        job.title = title;
        job.altTitle = altTitle;
        job.hints = hints;
        job.groupHint = cwd.isEmpty() ? QString() : QDir(cwd).dirName();
        job.text = text;
        ui_->start(job);
        return true;
    }

    const QString cli = cliPathFor(home);
    if (!QFileInfo::exists(cli)) {
        return refuse(QStringLiteral("找不到 Qoder CLI：%1").arg(cli));
    }
    p.process = new QProcess(this);
    // 桌面派生的环境带 SDK entrypoint 会让 CLI 拒启动（sdk_invalid_args）。
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const char *key : {"QODER_AGENT_SDK_ENTRYPOINT", "QODER_AGENT_SDK_DAEMON",
                            "QODER_AGENT_SDK_VERSION"}) {
        env.remove(QString::fromLatin1(key));
    }
    p.process->setProcessEnvironment(env);
    if (!cwd.isEmpty()) {
        p.process->setWorkingDirectory(cwd);
    }
    p.process->setProgram(cli);
    // --tools 是变长参数，prompt 必须跟在 -p 后面才不会被吞（实测 rc=42）。
    p.process->setArguments({QStringLiteral("--resume"), sessionId,
                             QStringLiteral("-p"), text});
    const QString sid = sessionId;
    connect(p.process, &QProcess::finished, this,
            [this, sid](int code, QProcess::ExitStatus status) {
                auto it = pending_.find(sid);
                if (it == pending_.end()) {
                    return;
                }
                if (status == QProcess::CrashExit || code != 0) {
                    const QString err = QString::fromUtf8(
                        it->process->readAllStandardError()).right(200);
                    const QString id = it->dispatchId;
                    it->process->deleteLater();
                    pending_.erase(it);
                    emit failed(id, QStringLiteral("CLI 退出码 %1：%2").arg(code).arg(err));
                }
            });
    p.process->start();
    if (!p.process->waitForStarted(3000)) {
        p.process->deleteLater();
        return refuse(QStringLiteral("CLI 启动失败：%1").arg(p.process->errorString()));
    }
    p.channel = Channel::Cli;
    pending_.insert(sessionId, p);
    if (!timer_->isActive()) {
        timer_->start();
    }
    return true;
}

QJsonArray SessionDispatch::takePluginDispatches(const QString &agentExe) {
    QJsonArray out;
    if (!supportsPluginChannel(agentExe)) {
        return out;
    }
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        if (it->channel != Channel::Plugin || it->pluginHanded) {
            continue;
        }
        // 多宿主共用 Plugin 通道（DSH + OpenSquilla）：取件必须按 exe 过滤，
        // 否则 DSH 插件会把 OpenSquilla 的派发领走（2026-11-08 接线时补）。
        if (it->agentExe.compare(agentExe, Qt::CaseInsensitive) != 0) {
            continue;
        }
        // 一次取件标记一次：ack 或超时前不会重复下发，防止插件重连后双注入。
        it->pluginHanded = true;
        QJsonObject o;
        o.insert(QStringLiteral("dispatch_id"), it->dispatchId);
        o.insert(QStringLiteral("session_id"), it->sessionId);
        o.insert(QStringLiteral("project"), it->project);
        o.insert(QStringLiteral("text"), it->text);
        if (!it->modelOverride.isEmpty()) {
            o.insert(QStringLiteral("model"), it->modelOverride);
        }
        out.append(o);
    }
    return out;
}

bool SessionDispatch::pluginAck(const QString &dispatchId, bool ok,
                                const QString &error) {
    bool handled = false;
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        if (it->dispatchId != dispatchId) {
            continue;
        }
        const Pending p = it.value();
        pending_.erase(it);
        handled = true;
        if (ok) {
            // 注入同步落 durable 账（DSH inbox / OpenSquilla ingress receipt）：
            // 这就是「确实到了那条会话」的回执，与 WorkBuddy jsonl user 行同级。
            emit receipt(p.dispatchId, p.agentExe, p.sessionId, p.project, p.text);
        } else {
            emit failed(p.dispatchId,
                        error.isEmpty() ? QStringLiteral("桥/插件拒绝注入")
                                        : error);
        }
        break;
    }
    if (pending_.isEmpty() && timer_->isActive()) {
        timer_->stop();
    }
    return handled;
}

bool SessionDispatch::control(const QString &agentExe, const QString &sessionId,
                              const QString &action, const QString &text,
                              QString *reason, QString *controlIdOut) {
    const auto refuse = [reason](const QString &why) {
        if (reason != nullptr) {
            *reason = why;
        }
        return false;
    };
    if (!supportsPluginChannel(agentExe)) {
        return refuse(QStringLiteral(
            "该宿主没有停止/插话通道（当前只有 DSH / OpenSquilla 走桥插件）"));
    }
    if (sessionId.trimmed().isEmpty()) {
        return refuse(QStringLiteral("没关联会话，停不了"));
    }
    if (action != QLatin1String("stop") && action != QLatin1String("steer")) {
        return refuse(QStringLiteral("不认识的控制动作：%1").arg(action));
    }
    if (action == QLatin1String("steer") && text.trimmed().isEmpty()) {
        return refuse(QStringLiteral("插话内容为空"));
    }
    for (auto it = controls_.constBegin(); it != controls_.constEnd(); ++it) {
        // 同一条会话连点：第一件还没回执时不排队——多半是在催同一次停止，
        // 排第二件只会让第二件超时后冒一条假失败。
        if (it->sessionId == sessionId &&
            it->agentExe.compare(agentExe, Qt::CaseInsensitive) == 0) {
            return refuse(QStringLiteral("这条会话已有停止/插话在途，等回执再点"));
        }
    }
    Control c;
    c.controlId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    c.agentExe = agentExe;
    c.sessionId = sessionId;
    c.action = action;
    c.text = action == QLatin1String("steer") ? text : QString();
    c.clock.start();
    if (controlIdOut != nullptr) {
        *controlIdOut = c.controlId;
    }
    controls_.insert(c.controlId, c);
    if (!timer_->isActive()) {
        timer_->start();
    }
    return true;
}

QJsonArray SessionDispatch::takeControls(const QString &agentExe) {
    QJsonArray out;
    if (!supportsPluginChannel(agentExe)) {
        return out;
    }
    for (auto it = controls_.begin(); it != controls_.end(); ++it) {
        if (it->handed) {
            continue;
        }
        if (it->agentExe.compare(agentExe, Qt::CaseInsensitive) != 0) {
            continue;
        }
        it->handed = true;  // 一次取件：超时前不重复下发，插件重连也不会双执行
        QJsonObject o;
        o.insert(QStringLiteral("control_id"), it->controlId);
        o.insert(QStringLiteral("session_id"), it->sessionId);
        o.insert(QStringLiteral("action"), it->action);
        if (!it->text.isEmpty()) {
            o.insert(QStringLiteral("text"), it->text);
        }
        out.append(o);
    }
    return out;
}

bool SessionDispatch::controlAck(const QString &controlId, bool ok,
                                 const QString &error) {
    auto it = controls_.find(controlId);
    if (it == controls_.end()) {
        return false;  // 回复的是一条已超时/重复的件：调用方回 404
    }
    const Control c = it.value();
    controls_.erase(it);
    if (ok) {
        emit controlDone(c.controlId, c.agentExe, c.sessionId, c.action);
    } else {
        emit controlFailed(
            c.controlId, c.agentExe, c.sessionId, c.action,
            error.isEmpty() ? QStringLiteral("宿主拒绝了这次控制") : error);
    }
    if (pending_.isEmpty() && controls_.isEmpty()) {
        timer_->stop();
    }
    return true;
}

bool SessionDispatch::switchModel(const QString &agentExe,
                                  const QString &sessionId,
                                  const QJsonObject &selection, QString *reason,
                                  QString *modelIdOut) {
    const auto refuse = [reason](const QString &why) {
        if (reason != nullptr) {
            *reason = why;
        }
        return false;
    };
    if (!supportsPluginChannel(agentExe)) {
        return refuse(QStringLiteral(
            "这个宿主没有换模型通道（当前只有 DSH / OpenSquilla 走桥插件）"));
    }
    if (sessionId.trimmed().isEmpty()) {
        return refuse(QStringLiteral("没关联会话，切不了"));
    }
    const QString pid =
        selection.value(QStringLiteral("providerId")).toString().trimmed();
    const QString mid =
        selection.value(QStringLiteral("modelId")).toString().trimmed();
    if (pid.isEmpty() || mid.isEmpty()) {
        return refuse(QStringLiteral(
            "换模型缺字段（providerId / modelId），未发"));
    }
    for (auto it = modelSwitches_.constBegin(); it != modelSwitches_.constEnd();
         ++it) {
        // 同会话连点：第一件还没回执时不再排第二件（多半是同一个选择重复提交）。
        if (it->sessionId == sessionId &&
            it->agentExe.compare(agentExe, Qt::CaseInsensitive) == 0) {
            return refuse(QStringLiteral("这条会话已有换模型在途，等回执再切"));
        }
    }
    ModelSwitch m;
    m.modelId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m.agentExe = agentExe;
    m.sessionId = sessionId;
    m.provider = pid;
    m.model = mid;
    m.selection = selection;
    m.clock.start();
    if (modelIdOut != nullptr) {
        *modelIdOut = m.modelId;
    }
    modelSwitches_.insert(m.modelId, m);
    if (!timer_->isActive()) {
        timer_->start();
    }
    return true;
}

QJsonArray SessionDispatch::takeModels(const QString &agentExe) {
    QJsonArray out;
    if (!supportsPluginChannel(agentExe)) {
        return out;
    }
    for (auto it = modelSwitches_.begin(); it != modelSwitches_.end(); ++it) {
        if (it->handed) {
            continue;
        }
        if (it->agentExe.compare(agentExe, Qt::CaseInsensitive) != 0) {
            continue;
        }
        it->handed = true;  // 一次取件：超时前不重复下发，插件重连也不会双切
        QJsonObject o;
        o.insert(QStringLiteral("model_id"), it->modelId);
        o.insert(QStringLiteral("session_id"), it->sessionId);
        o.insert(QStringLiteral("providerId"), it->provider);
        o.insert(QStringLiteral("modelId"), it->model);
        const QJsonObject options =
            it->selection.value(QStringLiteral("options")).toObject();
        if (!options.isEmpty()) {
            o.insert(QStringLiteral("options"), options);
        }
        out.append(o);
    }
    return out;
}

bool SessionDispatch::modelAck(const QString &modelId, bool ok,
                               const QString &error) {
    auto it = modelSwitches_.find(modelId);
    if (it == modelSwitches_.end()) {
        return false;  // 回复的是一条已超时/重复的件：调用方回 404
    }
    const ModelSwitch m = it.value();
    modelSwitches_.erase(it);
    if (ok) {
        emit modelDone(m.modelId, m.agentExe, m.sessionId, m.provider, m.model);
    } else {
        emit modelFailed(m.modelId, m.agentExe, m.sessionId, m.provider, m.model,
                         error.isEmpty() ? QStringLiteral("宿主拒绝了这次切换")
                                         : error);
    }
    if (pending_.isEmpty() && controls_.isEmpty() && modelSwitches_.isEmpty()) {
        timer_->stop();
    }
    return true;
}

void SessionDispatch::poll() {
    const QStringList keys = pending_.keys();
    for (const QString &sid : keys) {
        auto it = pending_.find(sid);
        if (it == pending_.end()) {
            continue;
        }
        Pending p = it.value();
        if (p.channel == Channel::Zcode) {
            // ZCode 通道：回执/失败走 ZcodeDispatch 信号，这里不读会话库。
            continue;
        }
        if (p.channel == Channel::Plugin) {
            // 插件通道不读会话库：回执走 ack。取件窗口超时按「插件有没有来
            // 取过件」分两种说法（2026-11-20）：handed=false = 插件压根没轮询
            // （宿主没开/插件没加载）；handed=true = 插件取了件但没回 ack
            // （注入那步卡住、插件被重载、或另一个消费者的轮询把件取走了）。
            // 一句「没来取件」把这两种混在一起，排障时会把人带偏。
            if (p.clock.elapsed() > kPluginAckTimeoutMs) {
                const QString id = p.dispatchId;
                const bool osq = p.agentExe.compare(
                                     QStringLiteral("OpenSquilla.exe"),
                                     Qt::CaseInsensitive) == 0;
                const bool handed = p.pluginHanded;
                pending_.erase(it);
                if (osq) {
                    emit failed(id,
                                handed ? QStringLiteral(
                                             "OpenSquilla 桥取了件但没回执——网关那条"
                                             "注入多半卡住了，重开 OpenSquilla 再试")
                                       : QStringLiteral(
                                             "OpenSquilla 桥没来取件（OpenSquilla 没开或"
                                             "桥过旧），派发取消"));
                } else {
                    emit failed(id,
                                handed ? QStringLiteral(
                                             "DSH 插件取了件但 25 秒没回执——注入那一步"
                                             "没落地（插件被重载/宿主卡住），重开 "
                                             "DeepSeek Harness 再试")
                                       : QStringLiteral(
                                             "DSH 插件没来取件——多半是 DeepSeek Harness "
                                             "开着但插件没加载，关掉它重开一次再派"));
                }
            }
            continue;
        }
        bool got = false;
        bool timedOut = false;
        QFile f(p.path);
        if (f.open(QIODevice::ReadOnly)) {
            f.seek(p.offset);
            const QByteArray chunk = f.readAll();
            const qsizetype cut = chunk.lastIndexOf('\n');
            if (cut >= 0) {
                // 只推进到完整行边界，半行留到下一轮。
                it->offset += cut + 1;
                for (const QByteArray &line : chunk.left(cut).split('\n')) {
                    QString text;
                    if (userTextOf(line, &text) && text.contains(p.text)) {
                        got = true;
                        break;
                    }
                }
            }
        }
        if (!got && p.clock.elapsed() > kReceiptTimeoutMs) {
            timedOut = true;
        }
        if (got || timedOut) {
            if (p.process != nullptr) {
                p.process->deleteLater();
            }
            pending_.erase(it);
            if (got) {
                emit receipt(p.dispatchId, p.agentExe, p.sessionId, p.project, p.text);
            } else {
                emit failed(p.dispatchId,
                            QStringLiteral("回执超时（CLI 进程可能仍在跑）"));
            }
        }
    }
    // 控制件（停止/插话）不想等插件 ack 的那套 25s：10s 没回执就认通道没起来。
    // 与派发同用一个 1s 定时器——它们都是「等宿主回话」的小队列。
    const QStringList controlIds = controls_.keys();
    for (const QString &cid : controlIds) {
        auto cit = controls_.find(cid);
        if (cit == controls_.end()) {
            continue;
        }
        if (cit->clock.elapsed() > kControlTimeoutMs) {
            const QString id = cit->controlId;
            const QString exe = cit->agentExe;
            const QString sid = cit->sessionId;
            const QString action = cit->action;
            const bool handed = cit->handed;
            controls_.erase(cit);
            emit controlFailed(
                id, exe, sid, action,
                handed ? QStringLiteral(
                             "宿主取了件但没回执（注入/取消那一步没落地）——重开宿主再试")
                       : QStringLiteral(
                             "宿主没来取件（没开或插件没加载）——控制没生效"));
        }
    }
    // 换模型件：切换可能触发一次冷会话唤醒（拿 writer），比停止慢，给 20s。
    const QStringList modelIds = modelSwitches_.keys();
    for (const QString &mid : modelIds) {
        auto mit = modelSwitches_.find(mid);
        if (mit == modelSwitches_.end()) {
            continue;
        }
        if (mit->clock.elapsed() > kModelSwitchTimeoutMs) {
            const QString id = mit->modelId;
            const QString exe = mit->agentExe;
            const QString sid = mit->sessionId;
            const QString provider = mit->provider;
            const QString model = mit->model;
            const bool handed = mit->handed;
            modelSwitches_.erase(mit);
            emit modelFailed(
                id, exe, sid, provider, model,
                handed ? QStringLiteral(
                             "宿主取了件但没回执（切模型那一步没落地）——重开宿主再试")
                       : QStringLiteral(
                             "宿主没来取件（没开或插件没加载）——模型没换"));
        }
    }
    if (pending_.isEmpty() && controls_.isEmpty() && modelSwitches_.isEmpty()) {
        timer_->stop();
    }
}
