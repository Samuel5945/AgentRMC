#include "core/WorkItems.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QStringList>
#include <QTemporaryDir>

#include <cstdio>

namespace {

int failures = 0;

void check(const char *name, bool ok) {
    if (ok) {
        std::printf("PASS %s\n", name);
    } else {
        std::printf("FAIL %s\n", name);
        ++failures;
    }
}

}  // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    if (!dir.isValid()) {
        std::printf("FAIL temp dir\n");
        return 1;
    }
    const QString path = dir.path() + "/work-items.json";
    WorkItemStore store(path);

    const WorkItem first = store.upsert(
        "hook", "WorkBuddyAI.exe", "s1", "D:/repo", "permission",
        "WorkBuddy AI", "等你确认 Bash", "WorkBuddyAI.exe", "tool-1");
    check("permission creates a needs-me item",
          first.stage == "needs-me" && store.attentionCount() == 1 &&
              !first.id.isEmpty());

    const WorkItem again = store.upsert(
        "hook", "WorkBuddyAI.exe", "s1", "D:/repo", "permission",
        "WorkBuddy AI", "等你确认 Bash", "WorkBuddyAI.exe", "tool-1");
    check("same tool_use_id updates instead of duplicating",
          again.id == first.id && store.items().size() == 1);

    const WorkItem second = store.upsert(
        "hook", "WorkBuddyAI.exe", "s1", "D:/repo", "permission",
        "WorkBuddy AI", "等你确认 Write", "WorkBuddyAI.exe", "tool-2");
    check("a second permission merges into the session's live item",
          second.id == first.id && store.items().size() == 1 &&
              second.message == "等你确认 Write" &&
              store.attentionCount() == 1);

    check("resolveSession closes the live needs-me item",
          store.resolveSession("s1") && store.attentionCount() == 0);

    const WorkItem stop = store.upsert(
        "hook", "WorkBuddyAI.exe", "s1", "D:/repo", "stop", "WorkBuddy AI",
        "WorkBuddy AI：改好了", "WorkBuddyAI.exe", "");
    check("stop creates a review item", stop.stage == "review" &&
                                           store.attentionCount() == 1);

    check("ack removes it from attention",
          store.ack(stop.id) && store.attentionCount() == 0);

    WorkItemStore reloaded(path);
    check("reload keeps items and state",
          reloaded.load() && reloaded.items().size() == 2 &&
              reloaded.attentionCount() == 0);

    check("clearFinished removes done items",
          reloaded.clearFinished() && reloaded.items().isEmpty());

    WorkItemStore dedupe(dir.path() + "/dedupe.json");
    const WorkItem d1 = dedupe.upsert("hook", "WorkBuddyAI.exe", "s2", "",
                                      "permission", "WorkBuddy AI", "确认 A",
                                      "WorkBuddyAI.exe");
    const WorkItem d2 = dedupe.upsert("hook", "WorkBuddyAI.exe", "s2", "",
                                      "permission", "WorkBuddy AI", "确认 A",
                                      "WorkBuddyAI.exe");
    check("no event id dedupes a quick retry",
          d1.id == d2.id && dedupe.items().size() == 1);

    WorkItemStore lifecycle(dir.path() + "/lifecycle.json");
    const WorkItem voice = lifecycle.upsert(
        "voice", "WorkBuddyAI.exe", "", "", "voice", "WorkBuddy AI",
        "帮我改一下这个报错", "WorkBuddyAI.exe");
    check("voice handoff creates a working item",
          voice.stage == "working" && lifecycle.attentionCount() == 0);

    const WorkItem perm = lifecycle.upsert(
        "hook", "WorkBuddyAI.exe", "s9", "D:/repo", "permission",
        "WorkBuddy AI", "等你确认 Bash", "WorkBuddyAI.exe", "p1");
    check("permission merges into the voice working item",
          perm.id == voice.id && perm.stage == "needs-me" &&
              perm.sessionId == "s9" && lifecycle.attentionCount() == 1);

    const WorkItem done = lifecycle.upsert(
        "hook", "WorkBuddyAI.exe", "s9", "D:/repo", "stop", "WorkBuddy AI",
        "WorkBuddy AI：改好了", "WorkBuddyAI.exe", "");
    check("stop merges the same item into review",
          done.id == voice.id && done.stage == "review" &&
              lifecycle.attentionCount() == 1);

    WorkItemStore progress(dir.path() + "/progress.json");
    // 种子用 MCP 主动上报的 working 卡（voice 回执会被 stop 的 lineage 规则
    // 提前结案，不适合当这条链的起点）。
    const WorkItem pSeed = progress.report(
        "WorkBuddyAI.exe", "WorkBuddyAI.exe", "s10", "D:/repo", "progress",
        "WorkBuddy AI", "写发布说明");
    const WorkItem p2 = progress.upsert(
        "hook", "WorkBuddyAI.exe", "s10", "D:/repo", "progress",
        "WorkBuddy AI", "正在打包", "WorkBuddyAI.exe", "", true);
    check("hook progress refreshes the live working item",
          p2.id == pSeed.id && p2.stage == "working" &&
              p2.message == "正在打包" && progress.items().size() == 1);

    const WorkItem pOrphan = progress.upsert(
        "hook", "WorkBuddyAI.exe", "s10b", "D:/repo", "progress",
        "WorkBuddy AI", "随手聊天的回声", "WorkBuddyAI.exe", "", true);
    check("hook progress with no live card creates nothing",
          pOrphan.id.isEmpty() && progress.items().size() == 1);

    const WorkItem pstop = progress.upsert(
        "hook", "WorkBuddyAI.exe", "s10", "D:/repo", "stop", "WorkBuddy AI",
        "WorkBuddy AI：完成", "WorkBuddyAI.exe", "");
    check("stop closes the progress item as review",
          pstop.id == pSeed.id && pstop.stage == "review" &&
              progress.attentionCount() == 1);

    const WorkItem pNeed = progress.upsert(
        "hook", "WorkBuddyAI.exe", "s10c", "D:/repo", "permission",
        "WorkBuddy AI", "等你确认 Bash", "WorkBuddyAI.exe", "");
    const WorkItem pVsNeed = progress.upsert(
        "hook", "WorkBuddyAI.exe", "s10c", "D:/repo", "progress",
        "WorkBuddy AI", "思考中", "WorkBuddyAI.exe", "", true);
    check("progress does not overwrite the needs-me card",
          pVsNeed.id.isEmpty() && pNeed.stage == "needs-me" &&
              pNeed.message == "等你确认 Bash" && progress.items().size() == 2);

    WorkItemStore reviews(dir.path() + "/reviews.json");
    const WorkItem oldReview = reviews.upsert(
        "hook", "WorkBuddyAI.exe", "s11", "D:/repo", "stop", "WorkBuddy AI",
        "old review", "WorkBuddyAI.exe", "");
    // 主动上报（mcp）的 progress 仍可建卡并归档旧验收；事件回声（hook）无卡不建。
    const WorkItem next = reviews.report(
        "WorkBuddyAI.exe", "WorkBuddyAI.exe", "s11", "D:/repo", "progress",
        "WorkBuddy AI", "new turn");
    check("new activity archives the session's old review",
          oldReview.stage == "review" && next.stage == "working" &&
              reviews.attentionCount() == 0);

    const WorkItem dupStop1 = reviews.upsert(
        "hook", "WorkBuddyAI.exe", "s12", "D:/repo", "stop", "WorkBuddy AI",
        "done once", "WorkBuddyAI.exe", "");
    const WorkItem dupStop2 = reviews.upsert(
        "hook", "WorkBuddyAI.exe", "s12", "D:/repo", "stop", "WorkBuddy AI",
        "done once", "WorkBuddyAI.exe", "");
    check("duplicate stop keeps one review item",
          dupStop1.id == dupStop2.id && dupStop2.stage == "review" &&
              reviews.items().size() == 3);

    check("turn-start archives the session's review",
          reviews.resolveReviews("s12") && reviews.attentionCount() == 0);

    // 无 session 的重复 stop 不许每次多长一张卡（真机「WorkBuddy 待办堆到 56 条」那次：
    // 待办堆到 56 条，全是「做完了，等你回来看」的「未关联会话」）。
    // 这类卡没有 sessionId，closeOtherStates 收不了口，只能靠 upsert 认领
    // 同宿主最近那张 review。时间上也要放宽：截图里的卡是几小时前堆的。
    WorkItemStore noSession(dir.path() + "/no-session.json");
    const WorkItem ns1 = noSession.upsert(
        "hook", "WorkBuddy.exe", "", "D:/repo", "stop", "WorkBuddy",
        "WorkBuddy 做完了，等你回来看", "WorkBuddy.exe", "");
    const WorkItem ns2 = noSession.upsert(
        "hook", "WorkBuddy.exe", "", "D:/repo", "stop", "WorkBuddy",
        "WorkBuddy 做完了，等你回来看", "WorkBuddy.exe", "");
    const WorkItem ns3 = noSession.upsert(
        "hook", "WorkBuddy.exe", "", "D:/repo", "stop", "WorkBuddy",
        "WorkBuddy 做完了，等你回来看", "WorkBuddy.exe", "");
    check("session-less repeated stop keeps ONE card",
          ns1.id == ns2.id && ns2.id == ns3.id && noSession.items().size() == 1);

    check("session-less repeated stop keeps review + attention",
          ns3.stage == "review" && noSession.attentionCount() == 1);
    // 别的宿主不受影响：同一次无 session stop 不许认领别人的 review。
    const WorkItem nsOther = noSession.upsert(
        "hook", "ZCode.exe", "", "D:/repo", "stop", "ZCode",
        "ZCode 做完了", "ZCode.exe", "");
    check("a different agent still gets its own review",
          nsOther.id != ns3.id && noSession.items().size() == 2);

    // MCP 的 pet_work_update：stage 映射到既有 kind，走同一条合并逻辑。
    WorkItemStore reported(dir.path() + "/reported.json");
    const WorkItem rProgress = reported.report(
        "WorkBuddyAI.exe", "WorkBuddyAI.exe", "m1", "D:/repo", "progress",
        "WorkBuddy AI", "在改 MainWindow");
    check("report progress lands as working",
          rProgress.stage == "working" && rProgress.source == "mcp" &&
              reported.attentionCount() == 0);

    const WorkItem rBlocked = reported.report(
        "WorkBuddyAI.exe", "WorkBuddyAI.exe", "m1", "D:/repo", "blocked",
        "WorkBuddy AI", "缺一个 token");
    check("report blocked turns the same item into needs-me",
          rBlocked.id == rProgress.id && rBlocked.stage == "needs-me" &&
              reported.attentionCount() == 1);

    const WorkItem rReady = reported.report(
        "WorkBuddyAI.exe", "WorkBuddyAI.exe", "m1", "D:/repo", "ready",
        "WorkBuddy AI", "改完了");
    check("report ready turns it into review",
          rReady.id == rProgress.id && rReady.stage == "review" &&
              reported.items().size() == 1);

    // voice 回执与 stop 的归属（真机 16:29 错标复核）：
    // 1) session 无活跃卡 → stop 吸收进 voice 卡（续聊/新任务首轮）；
    // 2) session 已有活跃卡 → stop 归该 session 的卡，voice 回执结案不吸收。
    WorkItemStore own(dir.path() + "/voice-owned.json");
    const WorkItem v1 = own.upsert("voice", "WorkBuddy.exe", "", "", "voice",
                                   "WorkBuddy", "派活句一", "WorkBuddy.exe");
    const WorkItem s1 = own.upsert("hook", "WorkBuddy.exe", "sA", "D:/repo",
                                   "stop", "WorkBuddy", "收到",
                                   "WorkBuddy.exe", "");
    check("untracked session stop merges into the voice receipt",
          s1.id == v1.id && s1.stage == "review" && s1.sessionId == "sA");
    check("ack the merged review", own.ack(s1.id));

    const WorkItem v2 = own.upsert("voice", "WorkBuddy.exe", "", "", "voice",
                                   "WorkBuddy", "派活句二", "WorkBuddy.exe");
    const WorkItem s2 = own.upsert("hook", "WorkBuddy.exe", "sA", "D:/repo",
                                   "stop", "WorkBuddy", "收到二",
                                   "WorkBuddy.exe", "");
    check("acked session is untracked again: stop merges into new receipt",
          s2.id == v2.id && s2.stage == "review");

    const WorkItem foreign = own.upsert("hook", "WorkBuddy.exe", "sB",
                                        "D:/repo", "stop", "WorkBuddy",
                                        "用户自己的会话跑完了",
                                        "WorkBuddy.exe", "");
    check("foreign session gets its own review",
          foreign.stage == "review" && foreign.id != v2.id);
    const WorkItem v3 = own.upsert("voice", "WorkBuddy.exe", "", "", "voice",
                                   "WorkBuddy", "派活句三", "WorkBuddy.exe");
    const WorkItem sB2 = own.upsert("hook", "WorkBuddy.exe", "sB", "D:/repo",
                                    "stop", "WorkBuddy", "用户会话又跑完了",
                                    "WorkBuddy.exe", "");
    bool v3done = false;
    QString v3msg;
    for (const WorkItem &item : own.items()) {
        if (item.id == v3.id) {
            v3done = item.done;
            v3msg = item.message;
        }
    }
    check("tracked session stop does not relabel the voice receipt",
          v3done && v3msg == QStringLiteral("派活句三") &&
              sB2.sessionId == "sB" && sB2.id != v3.id);

    const WorkItem rBogus = reported.report(
        "WorkBuddyAI.exe", "", "m1", "D:/repo", "done-ish", "WorkBuddy AI", "");
    check("unknown stage is rejected instead of silently accepted",
          rBogus.id.isEmpty() && reported.items().size() == 1);

    // 会话身份优先于宿主身份：同一个宿主并行开两个会话时不许串单。
    WorkItemStore parallel(dir.path() + "/parallel.json");
    const WorkItem pa = parallel.upsert("hook", "Qoder.exe", "qa", "D:/repo",
                                        "progress", "Qoder", "在改 WorkItems",
                                        "Qoder.exe", "");
    const WorkItem pb = parallel.upsert("hook", "Qoder.exe", "qb", "D:/repo",
                                        "permission", "Qoder", "等你确认 Bash",
                                        "Qoder.exe", "t1");
    check("two sessions of one host keep separate items",
          pa.id != pb.id && parallel.items().size() == 2);
    const WorkItem pa2 = parallel.upsert("hook", "Qoder.exe", "qa", "D:/repo",
                                         "stop", "Qoder", "改完了",
                                         "Qoder.exe", "");
    bool qbIntact = false;
    for (const WorkItem &item : parallel.items()) {
        if (item.sessionId == "qb" && item.stage == "needs-me" &&
            item.message == QStringLiteral("等你确认 Bash")) {
            qbIntact = true;
        }
    }
    check("a session's stop updates its own card, not the other one",
          pa2.id == pa.id && pa2.stage == "review" && qbIntact &&
              parallel.items().size() == 2);

    // 不带会话身份的上报（老宿主、MCP 拿不到 session）：只有一个候选才认领。
    WorkItemStore solo(dir.path() + "/solo.json");
    const WorkItem bound1 = solo.upsert("hook", "Qoder.exe", "q1", "D:/repo",
                                        "progress", "Qoder", "在改桥接",
                                        "Qoder.exe", "");
    const WorkItem adopted = solo.report("Qoder.exe", "Qoder.exe", "", "D:/repo",
                                         "blocked", "Qoder", "缺一个 token");
    check("session-less report updates the only live card of that host",
          adopted.id == bound1.id && adopted.stage == "needs-me" &&
              solo.items().size() == 1);
    const WorkItem bound2 = solo.upsert("hook", "Qoder.exe", "q2", "D:/repo",
                                        "progress", "Qoder", "另一个会话在跑",
                                        "Qoder.exe", "");
    const WorkItem orphan = solo.report("Qoder.exe", "Qoder.exe", "", "D:/repo",
                                        "progress", "Qoder", "说不清是谁的进度");
    check("two live sessions leave the unattributed report unbound",
          orphan.id != bound1.id && orphan.id != bound2.id &&
              orphan.sessionId.isEmpty() && orphan.stage == "working" &&
              solo.items().size() == 3);

    WorkItemStore projects(dir.path() + "/projects.json");
    const WorkItem other = projects.upsert(
        "voice", "Qoder.exe", "", "D:/other", "voice", "Qoder",
        "另一个仓库的派活", "Qoder.exe");
    const WorkItem here = projects.report("Qoder.exe", "Qoder.exe", "",
                                          "D:/repo", "progress", "Qoder",
                                          "这个仓库的进度");
    check("a different project is not the same work item",
          here.id != other.id && projects.items().size() == 2);

    // 认领之后还要留得住判据：不带项目的上报不许把卡片的项目抹成空。
    WorkItemStore keep(dir.path() + "/keep-project.json");
    const WorkItem k1 = keep.upsert("hook", "Qoder.exe", "k1", "D:/repo",
                                    "progress", "Qoder", "在改桥接",
                                    "Qoder.exe", "");
    const WorkItem k2 = keep.report("Qoder.exe", "Qoder.exe", "", "", "progress",
                                    "Qoder", "没带项目的进度");
    check("a report without a project keeps the card's project",
          k2.id == k1.id && k2.project == "D:/repo" && keep.items().size() == 1);

    // 历史脏数据收敛（「WorkBuddy 待办堆到 56 条」那次）：旧版把无 session 的
    // 重复 stop 每条都建成新卡，升级后这些卡还在文件里，靠 load() 按 dedupe
    // key 收敛——同一 key 只留最新一条未结案，其余归档。
    const QString legacyPath = dir.path() + "/legacy-dupes.json";
    {
        QJsonArray dupes;
        const QString sameKey = "WorkBuddy.exe:stop:abc";
        for (int i = 0; i < 5; ++i) {
            QJsonObject o{
                {"id", QString("dup-%1").arg(i)},
                {"source", "hook"},
                {"agent_exe", "WorkBuddy.exe"},
                {"session_id", ""},
                {"project", "D:/repo"},
                {"kind", "stop"},
                {"stage", "review"},
                {"title", "WorkBuddy"},
                {"message", "WorkBuddy 做完了，等你回来看"},
                {"raise", "WorkBuddy.exe"},
                {"dedupe_key", sameKey},
                {"created_at", QString("2026-11-29T02:0%1:00.000Z").arg(i)},
                {"updated_at", QString("2026-11-29T02:0%1:00.000Z").arg(i)},
                {"attention_since", QString("2026-11-29T02:0%1:00.000Z").arg(i)},
                {"done", false},
            };
            dupes.append(o);
        }
        QJsonObject root{{"version", 1}, {"items", dupes}};
        QFile f(legacyPath);
        f.open(QIODevice::WriteOnly);
        f.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        f.close();
    }
    WorkItemStore legacy(legacyPath);
    legacy.load();
    check("legacy duplicate reviews collapse to one open card",
          legacy.attentionCount() == 1 && legacy.openCount() == 1);
    check("collapse keeps the most recently updated duplicate",
          legacy.items().size() == 5 &&
              legacy.displayOrder().first().updatedAt ==
                  QDateTime::fromString("2026-11-29T02:04:00.000Z",
                                        Qt::ISODateWithMs));

    // 列表顺序与「等了多久」：一条新进度不该把等人的老账挤下去。
    {
        const QString fixture = dir.path() + "/order.json";
        QFile file(fixture);
        if (!file.open(QIODevice::WriteOnly)) {
            check("order fixture writable", false);
        } else {
            static const char *kJson = R"JSON({
  "version": 1,
  "items": [
    {"id":"A","source":"hook","agent_exe":"Qoder.exe","session_id":"sa","project":"D:/repo","kind":"permission","stage":"needs-me","title":"Qoder","message":"msg A","raise":"Qoder.exe","dedupe_key":"ka","created_at":"2026-11-06T09:00:00.000Z","updated_at":"2026-11-06T09:59:55.000Z","attention_since":"2026-11-06T09:30:00.000Z","done":false},
    {"id":"B","source":"hook","agent_exe":"Qoder.exe","session_id":"sb","project":"D:/repo","kind":"question","stage":"needs-me","title":"Qoder","message":"msg B","raise":"Qoder.exe","dedupe_key":"kb","created_at":"2026-11-06T06:00:00.000Z","updated_at":"2026-11-06T09:50:00.000Z","attention_since":"2026-11-06T07:00:00.000Z","done":false},
    {"id":"C","source":"hook","agent_exe":"ZCode.exe","session_id":"sc","project":"D:/repo","kind":"stop","stage":"review","title":"ZCode","message":"msg C","raise":"ZCode.exe","dedupe_key":"kc","created_at":"2026-11-06T09:55:00.000Z","updated_at":"2026-11-06T09:59:00.000Z","attention_since":"2026-11-06T09:59:00.000Z","done":false},
    {"id":"D","source":"hook","agent_exe":"Qoder.exe","session_id":"sd","project":"D:/repo","kind":"progress","stage":"working","title":"Qoder","message":"msg D","raise":"Qoder.exe","dedupe_key":"kd","created_at":"2026-11-06T08:00:00.000Z","updated_at":"2026-11-06T09:00:00.000Z","attention_since":"","done":false},
    {"id":"E","source":"hook","agent_exe":"Qoder.exe","session_id":"se","project":"D:/repo","kind":"progress","stage":"working","title":"Qoder","message":"msg E","raise":"Qoder.exe","dedupe_key":"ke","created_at":"2026-11-06T09:50:00.000Z","updated_at":"2026-11-06T09:59:50.000Z","attention_since":"","done":false},
    {"id":"F","source":"hook","agent_exe":"Qoder.exe","session_id":"sf","project":"D:/repo","kind":"permission","stage":"done","title":"Qoder","message":"msg F","raise":"Qoder.exe","dedupe_key":"kf","created_at":"2026-11-06T05:00:00.000Z","updated_at":"2026-11-06T05:30:00.000Z","attention_since":"","done":true}
  ]
})JSON";
            file.write(kJson);
            file.close();
            WorkItemStore ordered(fixture);
            const bool loaded = ordered.load();
            const QDateTime now = QDateTime::fromString(
                QStringLiteral("2026-11-06T10:00:00.000Z"), Qt::ISODateWithMs);
            const QVector<WorkItem> view = ordered.displayOrder();
            QStringList ids;
            for (const WorkItem &item : view) {
                ids << item.id;
            }
            const bool shaped = loaded && now.isValid() && view.size() == 5 &&
                                ids == QStringList{"B", "A", "C", "E", "D"};
            check("display order skips closed items and queues by wait start",
                  shaped);
            // 后面三条按 id 取，不靠位置：顺序一错就把它们一起跳过的话，
            // 「没报错」就只是「没跑到」。
            const auto byId = [&view](const char *id) {
                for (const WorkItem &item : view) {
                    if (item.id == QLatin1String(id)) {
                        return item;
                    }
                }
                return WorkItem{};
            };
            const WorkItem a = byId("A");
            const WorkItem d = byId("D");
            const WorkItem e = byId("E");
            check("waited time reads from the attention clock, not the last event",
                  !a.id.isEmpty() && a.waitedSecs(now) == 1800 &&
                      !e.id.isEmpty() && e.waitedSecs(now) == -1);
            check("a working card silent for 30+ minutes is stale",
                  !d.id.isEmpty() && d.staleWorking(now) &&
                      !e.staleWorking(now) && !a.staleWorking(now));
            // JSON 队列要和面板同序，已结案的不丢、排在后面。
            const QJsonArray api = QJsonDocument::fromJson(ordered.toJson().toUtf8())
                                       .object()
                                       .value(QStringLiteral("items"))
                                       .toArray();
            QStringList apiIds;
            for (const QJsonValue &value : api) {
                apiIds << value.toObject().value(QStringLiteral("id")).toString();
            }
            check("the JSON queue reads in the panel's order and keeps history",
                  apiIds == QStringList{"B", "A", "C", "E", "D", "F"});
        }
    }

    // 同一会话只留一张活卡：状态变了要把旧账翻篇，包括历史里已经攒下的重复卡。
    {
        const QString dupFile = dir.path() + "/dup-session.json";
        QFile file(dupFile);
        if (!file.open(QIODevice::WriteOnly)) {
            check("dup fixture writable", false);
        } else {
            // 时间相对当前生成：合并窗口只有 30 分钟，写死日期会在第二天
            // 变成「两张都太旧」而误报（2026-11-07 实测）。
            const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
            const QString fresh = nowUtc.addSecs(-60).toString(Qt::ISODateWithMs);
            const QString older = nowUtc.addSecs(-3600).toString(Qt::ISODateWithMs);
            static const char *kDupTmpl = R"JSON({"version":1,"items":[
{"id":"N","source":"hook","agent_exe":"Qoder.exe","session_id":"dup","project":"D:/repo","kind":"progress","stage":"needs-me","title":"Qoder","message":"新的那条","raise":"Qoder.exe","dedupe_key":"kn","created_at":"__FRESH__","updated_at":"__FRESH__","attention_since":"__FRESH__","done":false},
{"id":"O","source":"hook","agent_exe":"Qoder.exe","session_id":"dup","project":"D:/repo","kind":"permission","stage":"needs-me","title":"Qoder","message":"老的那条","raise":"Qoder.exe","dedupe_key":"ko","created_at":"__OLDER__","updated_at":"__OLDER__","attention_since":"__OLDER__","done":false}
]})JSON";
            QString kDup = QString::fromUtf8(kDupTmpl);
            kDup.replace(QStringLiteral("__FRESH__"), fresh);
            kDup.replace(QStringLiteral("__OLDER__"), older);
            file.write(kDup.toUtf8());
            file.close();
            WorkItemStore dup(dupFile);
            const bool loaded = dup.load();
            const WorkItem refreshed = dup.upsert(
                "hook", "Qoder.exe", "dup", "D:/repo", "progress", "Qoder",
                "最新状态", "Qoder.exe", "");
            QStringList openIds;
            for (const WorkItem &item : dup.displayOrder()) {
                openIds << item.id;
            }
            check("one session keeps exactly one open card, the latest state",
                  loaded && refreshed.id == QStringLiteral("N") &&
                      refreshed.message == QStringLiteral("最新状态") &&
                      openIds == QStringList{"N"} && dup.openCount() == 1);

            // 新建那张卡也要守同一条不变式：同会话还挂着一条不在合并窗口里的
            // 旧状态（info），新状态上来要把它翻篇。
            const QString infoFile = dir.path() + "/dup-info.json";
            QFile infoFileHandle(infoFile);
            if (!infoFileHandle.open(QIODevice::WriteOnly)) {
                check("info fixture writable", false);
            } else {
                static const char *kInfo = R"JSON({"version":1,"items":[
{"id":"I","source":"mcp","agent_exe":"Qoder.exe","session_id":"inf1","project":"D:/repo","kind":"message","stage":"info","title":"Qoder","message":"一条旧提示","raise":"Qoder.exe","dedupe_key":"ki","created_at":"2026-11-06T09:50:00.000Z","updated_at":"2026-11-06T09:50:00.000Z","attention_since":"","done":false}
]})JSON";
                infoFileHandle.write(kInfo);
                infoFileHandle.close();
                WorkItemStore infoStore(infoFile);
                const bool infoLoaded = infoStore.load();
                const WorkItem infoFresh = infoStore.upsert(
                    "hook", "Qoder.exe", "inf1", "D:/repo", "permission",
                    "Qoder", "等你确认 Write", "Qoder.exe", "t-1");
                QStringList infoOpen;
                for (const WorkItem &item : infoStore.displayOrder()) {
                    infoOpen << item.id;
                }
                check("a new card for the same session closes the stale state",
                      infoLoaded &&
                          infoFresh.stage == QStringLiteral("needs-me") &&
                          infoOpen.size() == 1 && !infoOpen.contains("I") &&
                          infoStore.openCount() == 1);
            }
        }
    }

    {
        // 2026-11-07：WorkBuddy 内嵌 Qoder CN SDK 曾被 host.js 认成 Qoder CN；
        // 判据修好后同一 session 再报，活卡必须跟着改宿主，不能留在错名下。
        WorkItemStore fix(dir.path() + "/reattribute.json");
        const WorkItem wrong = fix.upsert(
            "hook", "Qoder CN.exe", "wb1", "D:/repo", "progress",
            "Qoder CN", "在跑", "Qoder CN.exe", "");
        const WorkItem right = fix.upsert(
            "hook", "WorkBuddy.exe", "wb1", "D:/repo", "stop",
            "WorkBuddy", "做完了", "WorkBuddy.exe", "");
        check("same session re-reported by another host corrects agent_exe",
              right.id == wrong.id &&
                  right.agentExe == QStringLiteral("WorkBuddy.exe") &&
                  fix.items().size() == 1);
    }

    {
        // 2026-11-08 审查复现：派发轮晚到的 turnFinished 若走 upsert(progress)，
        // 会把 hook 已经推到「待验收」的卡降回进行中（注意力列表里消失）。
        // 晚到回复只能补正文，档位不动。
        WorkItemStore late(dir.path() + "/late-reply.json");
        const WorkItem review = late.upsert("hook", "ZCode.exe", "zlate", "D:/repo",
                                            "stop", "ZCode", "做完了", "ZCode.exe");
        const bool patched = late.updateLiveMessage("zlate", "本轮正文：收到");
        check("late dispatch reply patches the review card without demoting it",
              patched && late.items().size() == 1 &&
                  late.items().first().stage == QStringLiteral("review") &&
                  late.items().first().message == QStringLiteral("本轮正文：收到") &&
                  late.attentionCount() == 1);
        check("late dispatch reply for an unknown session is a no-op",
              !late.updateLiveMessage("nobody", "x"));
    }

    {
        // 2026-11-16 用户实测「重启后旧卡变死卡」：工单落盘、待答请求账只在内存，
        // 重启后磁盘上的「等你处理」卡还在但请求已无账可查。原生端的对账判据是
        // 「插件已在线 + 该会话在待答账里没有请求」→ 归档；这里用 WorkItemStore
        // 的落盘/重载把那个场景搭出来，验「重载后仍是 needs-me（死卡）」以及
        // 「对账按 id 归档后不再计入注意力」，把判据依赖的数据形状钉住。
        const QString legacyPath = dir.path() + "/legacy.json";
        QString deadId;
        QString liveId;
        {
            WorkItemStore legacy(legacyPath);
            // 两张重启前留下的卡：一张的请求已经没了（dead），一张仍在等答。
            const WorkItem dead = legacy.upsert(
                "hook", "DeepSeek Harness.exe", "s-dead", "D:/repo",
                "permission", "DeepSeek Harness", "等你确认 pwd",
                "DeepSeek Harness.exe", "req-dead");
            const WorkItem live = legacy.upsert(
                "hook", "DeepSeek Harness.exe", "s-live", "D:/repo",
                "permission", "DeepSeek Harness", "等你确认 pwd",
                "DeepSeek Harness.exe", "req-live");
            deadId = dead.id;
            liveId = live.id;
        }
        WorkItemStore reloaded(legacyPath);
        const bool loaded = reloaded.load();
        check("restart keeps the needs-me cards on disk (they are the dead cards)",
              loaded && reloaded.attentionCount() == 2);
        // dedupeKey 末段就是请求 id：对账靠它把「这张卡对应的请求还在不在」
        // 对上号，这里钉住这个形状（改了拼法对账会静默失效）。
        QString deadKey;
        for (const WorkItem &item : reloaded.items()) {
            if (item.id == deadId) {
                deadKey = item.dedupeKey;
            }
        }
        check("dedupe key ends with the request id so reconciliation can match",
              deadKey.endsWith(QStringLiteral(":req-dead")));
        // 对账只归档「请求已不在账上」的那张，仍在等答的那张必须留着。
        const bool acked = reloaded.ack(deadId);
        check("reconciliation archives only the request-less legacy card",
              acked && reloaded.attentionCount() == 1 &&
                  reloaded.items().size() == 2);
        bool liveStillOpen = false;
        for (const WorkItem &item : reloaded.items()) {
            if (item.id == liveId) {
                liveStillOpen =
                    !item.done && item.stage == QStringLiteral("needs-me");
            }
        }
        check("a legacy card whose request is still pending is kept",
              liveStillOpen);
    }

    {
        // 手机红点口径：只数 needs-me，不含 review 与 working；attentionCount 旧口径不动。
        WorkItemStore b(dir.path() + "/badge.json");
        const WorkItem nm = b.upsert("hook", "Qoder.exe", "nm-1", "D:/a",
                                     "permission", "Qoder", "确认", "Qoder.exe", "e1");
        const WorkItem rv = b.upsert("hook", "WorkBuddyAI.exe", "rv-1", "D:/b",
                                     "stop", "WorkBuddy AI", "完成", "WorkBuddyAI.exe", "e2");
        b.upsert("live", "ZCode.exe", "wk-1", "D:/c", "progress", "ZCode",
                 "正在处理", "ZCode.exe", "");
        check("needsMeCount counts only needs-me (excludes review and working)",
              !nm.id.isEmpty() && !rv.id.isEmpty() &&
              b.needsMeCount() == 1 && b.attentionCount() == 2 && b.openCount() == 3);
        b.ack(nm.id);
        check("needsMeCount reaches 0 when only review remains",
              b.needsMeCount() == 0 && b.attentionCount() == 1);
    }
    {
        // syncLiveSessions：用 now0 作时间锚点，避免和 upsert 内部真实时钟比较时错位。
        WorkItemStore s(dir.path() + "/live.json");
        const QDateTime now0 = QDateTime::currentDateTimeUtc();
        const auto cardFor = [&s](const QString &sid) -> const WorkItem * {
            for (const WorkItem &it : s.items()) {
                if (!it.done && it.sessionId == sid) return &it;
            }
            return nullptr;
        };
        LiveSessionHit hA;
        hA.agentExe = "WorkBuddyAI.exe"; hA.sessionId = "sA";
        hA.project = "D:/p"; hA.title = "WorkBuddy AI"; hA.activityAt = now0;
        const bool added = s.syncLiveSessions({hA}, now0);
        const WorkItem *ca = cardFor("sA");
        check("live hit creates a working card without attention",
              added && ca != nullptr && ca->stage == "working" &&
              ca->source == "live" && s.needsMeCount() == 0);

        LiveSessionHit hA2 = hA;
        hA2.activityAt = now0.addSecs(5);
        const bool againChanged = s.syncLiveSessions({hA2}, now0.addSecs(10));
        check("repeat live hit refreshes heartbeat without duplicating card",
              !againChanged && s.openCount() == 1);

        // needs-me 绝不顶回 working
        s.upsert("hook", "ZCode.exe", "sB", "D:/b", "permission", "ZCode",
                 "等你确认", "ZCode.exe", "perm-b");
        LiveSessionHit hB;
        hB.agentExe = "ZCode.exe"; hB.sessionId = "sB"; hB.title = "ZCode";
        hB.activityAt = now0.addSecs(20);
        s.syncLiveSessions({hB}, now0.addSecs(20));
        check("live sync never overrides needs-me card",
              cardFor("sB") != nullptr && cardFor("sB")->stage == "needs-me");

        // review 在无新写入时保留；有新写入（新轮）才转回 working
        s.upsert("hook", "Qoder.exe", "sC", "D:/c", "stop", "Qoder",
                 "做完了", "Qoder.exe", "stop-c");
        LiveSessionHit hC;
        hC.agentExe = "Qoder.exe"; hC.sessionId = "sC"; hC.title = "Qoder";
        hC.activityAt = now0;  // 不晚于 review.updatedAt（≈now0 或之后几毫秒）
        s.syncLiveSessions({hC}, now0.addSecs(1));
        const bool keptReview = cardFor("sC") != nullptr &&
                                cardFor("sC")->stage == "review";
        hC.activityAt = now0.addSecs(12);
        s.syncLiveSessions({hC}, now0.addSecs(12));
        check("live sync keeps review until genuinely newer activity arrives",
              keptReview && cardFor("sC") != nullptr &&
              cardFor("sC")->stage == "working");

        // 销账后不复活，直到出现比销账更新的写入
        const QString aId = cardFor("sA") != nullptr ? cardFor("sA")->id : QString();
        s.ack(aId);
        const QDateTime afterAck = QDateTime::currentDateTimeUtc();
        LiveSessionHit hOld = hA;
        hOld.activityAt = now0;  // 早于销账时间
        s.syncLiveSessions({hOld}, afterAck.addSecs(5));
        const bool notResurrected = cardFor("sA") == nullptr;
        LiveSessionHit hNew = hA;
        hNew.activityAt = afterAck.addSecs(10);
        s.syncLiveSessions({hNew}, afterAck.addSecs(12));
        check("acked live card stays closed until newer session activity",
              notResurrected && cardFor("sA") != nullptr &&
              cardFor("sA")->stage == "working");
    }
    {
        // live 卡静默超时自动结案；桥 progress 回声能续命且不被默认文案覆盖。
        WorkItemStore q(dir.path() + "/live_quiet.json");
        const QDateTime now0 = QDateTime::currentDateTimeUtc();
        LiveSessionHit h;
        h.agentExe = "Qoder.exe"; h.sessionId = "qS"; h.project = "D:/q";
        h.title = "Qoder"; h.activityAt = now0;
        q.syncLiveSessions({h}, now0);
        q.upsert("hook", "Qoder.exe", "qS", "D:/q", "progress", "Qoder",
                 "调用 Bash 中", "Qoder.exe", "ev-q1", true);
        const bool stillOn = q.syncLiveSessions({}, now0.addSecs(30));
        const WorkItem *qc = nullptr;
        for (const WorkItem &it : q.items()) {
            if (it.sessionId == "qS" && !it.done) qc = &it;
        }
        check("live card survives quiet window and keeps progress message",
              !stillOn && qc != nullptr && qc->message == "调用 Bash 中");
        const bool closed = q.syncLiveSessions({}, now0.addSecs(200));
        bool stillOpen = false;
        for (const WorkItem &it : q.items()) {
            if (it.sessionId == "qS" && !it.done) stillOpen = true;
        }
        check("live working card auto-closes after quiet timeout",
              closed && !stillOpen && q.openCount() == 0);
    }
    {
        // 用户答完「等你处理」的提问/授权（插件 ack 送达）→ 卡自动翻回进行中。
        WorkItemStore r(dir.path() + "/answer_resume.json");
        const WorkItem q = r.upsert("hook", "DeepSeek Harness.exe", "s-ans",
                                    "D:/repo", "question", "DeepSeek Harness",
                                    "要选哪个？", "DeepSeek Harness.exe", "q-1");
        check("answer resume: card starts as needs-me",
              q.stage == "needs-me" && r.needsMeCount() == 1);
        check("answer resume: choosing turns needs-me into working",
              r.resumeAfterAnswer(q.id));
        const WorkItem *after = nullptr;
        for (const WorkItem &it : r.items()) {
            if (it.id == q.id) after = &it;
        }
        check("answer resume: stage working and out of needs-me count",
              after != nullptr && after->stage == "working" &&
                  r.needsMeCount() == 0 && r.attentionCount() == 0);
        // 翻回 working 后，宿主接下来的 progress 回声（echoOnly 只认 working）
        // 才又认得到这张卡 —— 不翻回时它会被 needs-me 守卫挡掉。
        const WorkItem echo = r.upsert(
            "hook", "DeepSeek Harness.exe", "s-ans", "D:/repo", "progress",
            "DeepSeek Harness", "读文件 …", "DeepSeek Harness.exe", "e-1", true);
        check("answer resume: progress echo updates the resumed card",
              echo.id == q.id && echo.stage == "working" &&
                  echo.message == "读文件 …");
        check("answer resume: already working is a no-op",
              !r.resumeAfterAnswer(q.id));
        WorkItemStore r2(dir.path() + "/answer_resume.json");
        bool persisted = false;
        if (r2.load()) {
            for (const WorkItem &it : r2.items()) {
                if (it.id == q.id && it.stage == "working") persisted = true;
            }
        }
        check("answer resume: state persists across reload", persisted);
    }

    std::printf(failures == 0 ? "\nALL PASS\n" : "\n%d FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
