#include "core/SessionDispatch.h"
#include "core/UiDispatch.h"
#include "core/AgentWindow.h"
#include "core/ZcodeDispatch.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <cstdio>
#include <functional>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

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
    // _core-only  harness 默认 DPI unaware：GetWindowRect 给虚拟化坐标而 UIA
    // 给物理坐标，侧栏相对坐标全错。主程序走 Qt Widgets 自带 PMv2，无此问题。
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    QCoreApplication app(argc, argv);

    // WorkBuddy 系走桌面可见 UIA 通道；Qoder CLI 被否决后休眠。
    check("channel: WorkBuddy mapped, Qoder dormant",
          SessionDispatch::configHomeFor("WorkBuddy.exe").endsWith("/.workbuddy") &&
              SessionDispatch::configHomeFor("WorkBuddyAI.exe")
                  .endsWith("/.workbuddy-ai") &&
              SessionDispatch::configHomeFor("Qoder CN.exe").isEmpty() &&
              SessionDispatch::configHomeFor("qoder.exe").isEmpty());
    check("ui channel supports WorkBuddy family only",
          UiDispatch::supports("WorkBuddy.exe") &&
              UiDispatch::supports("WorkBuddyAI.exe") &&
              !UiDispatch::supports("Qoder CN.exe"));
    // 2026-12-25 WorkBuddy 5.13.4 起 Electron 主进程改叫 *-app.exe（启动器仍叫
    // WorkBuddyAI.exe）：进程快照和窗口枚举都要认这个别名，否则手机会误判宿主
    // 没开并阻塞拉起，最后 POST 超时成「HTTP 0」。
    check("image alias: WorkBuddy 5.13.4 -app main process",
          AgentWindow::imageMatchesHost("WorkBuddyAI-app.exe",
                                        "WorkBuddyAI.exe") &&
              AgentWindow::imageMatchesHost(
                  "D:/apps/AIAPPS/WorkBuddyAI/WorkBuddyAI-app.exe",
                  "WorkBuddyAI.exe") &&
              AgentWindow::imageMatchesHost("WorkBuddy-app.exe",
                                            "WorkBuddy.exe") &&
              !AgentWindow::imageMatchesHost("WorkBuddyAI-app.exe",
                                             "WorkBuddy.exe") &&
              !AgentWindow::imageMatchesHost("chrome.exe",
                                             "WorkBuddyAI.exe"));
    check("row name: time suffix stripped, prefix match both ways",
          UiDispatch::cleanRowName("暮霞蓝橙昼夜双动态图标制作 2天前") ==
              QStringLiteral("暮霞蓝橙昼夜双动态图标制作") &&
              UiDispatch::rowMatches("链路探针要求只回复收到 1分钟前",
                                     QStringLiteral("链路探针要求只回复收到")) &&
              UiDispatch::rowMatches("链路探针要求只回复收到",
                                     QStringLiteral("链路探针要求只回复收到：请只回复「收到」")) &&
              !UiDispatch::rowMatches("随便给个选项 21小时前",
                                      QStringLiteral("设计一套新的OS11景深原案")));
    check("cli path per variant",
          SessionDispatch::cliPathFor("C:/x/.qoder-cn")
                  .endsWith("/bin/qoderclicn/qoderclicn.exe") &&
              SessionDispatch::cliPathFor("C:/x/.qoder")
                  .endsWith("/bin/qodercli/qodercli.exe"));

    QString text;
    check("user text: string content",
          SessionDispatch::userTextOf(
              R"({"type":"user","message":{"role":"user","content":"hello"}})",
              &text) &&
              text == "hello");
    check("user text: list content",
          SessionDispatch::userTextOf(
              R"({"type":"user","message":{"content":[{"type":"text","text":"a"},{"type":"tool_result","text":"x"},{"type":"text","text":"b"}]}})",
              &text) &&
              text == "ab");
    check("user text: assistant line ignored",
          !SessionDispatch::userTextOf(
              R"({"type":"assistant","message":{"content":"no"}})", &text));
    check("user text: WorkBuddy message+role=user",
          SessionDispatch::userTextOf(
              R"({"type":"message","message":{"role":"user","content":"wb"}})",
              &text) &&
              text == "wb");
    check("user text: WorkBuddy top-level role + input_text parts",
          SessionDispatch::userTextOf(
              R"({"type":"message","role":"user","content":[{"type":"input_text","text":"<system-reminder>x</system-reminder>real"}]})",
              &text) &&
              text.contains("real"));

    QTemporaryDir dir;
    const QString home = dir.path();
    const QString sid = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
    QDir().mkpath(home + "/projects/D--repo");
    QFile f(home + "/projects/D--repo/" + sid + ".jsonl");
    f.open(QIODevice::WriteOnly | QIODevice::Text);
    // 头部记录有 id 没 cwd：扫描必须继续到带 cwd 的记录（实测坑）。
    f.write(QStringLiteral(
                R"({"type":"workspace-directories","sessionId":"%1","directories":[]})")
                .arg(sid)
                .toUtf8());
    f.write("\n");
    f.write(QStringLiteral(
                R"({"type":"user","sessionId":"%1","cwd":"D:/repo","message":{"content":"hi"}})")
                .arg(sid)
                .toUtf8());
    f.write("\n");
    f.close();
    QString path, cwd;
    check("findSession: identity self-report + cwd",
          SessionDispatch::findSession(home, sid, &path, &cwd) &&
              path.endsWith(sid + ".jsonl") && cwd == "D:/repo");
    check("findSession: unknown id refused",
          !SessionDispatch::findSession(home, "ffffffff-0000-4000-8000-000000000000",
                                        &path, &cwd));
    // 宿主里改过名：侧栏显示 custom_title，jsonl 的 aiTitle 不跟着改。
    // 派发必须用当前标题点行，旧标题留作候选（2026-12-01 用户报「重命名后派发不了」）。
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                    QStringLiteral("dispatch_titles"));
        db.setDatabaseName(home + QStringLiteral("/workbuddy.db"));
        db.open();
        QSqlQuery q(db);
        q.exec("CREATE TABLE sessions(id TEXT, title TEXT, custom_title TEXT)");
        QSqlQuery i(db);
        i.prepare("INSERT INTO sessions VALUES(?,?,?)");
        i.addBindValue(sid);
        i.addBindValue(QStringLiteral("自动标题"));
        i.addBindValue(QStringLiteral("改过的名字"));
        i.exec();
        db.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("dispatch_titles"));
    {
        QString t, alt;
        QStringList hints;
        const bool ok2 = SessionDispatch::findSession(home, sid, &path, &cwd, &t,
                                                      &alt, &hints);
        check("findSession: 重命名后取宿主当前标题",
              ok2 && t == QStringLiteral("改过的名字") &&
                  hints == QStringList{QStringLiteral("改过的名字")});
    }
    // 没重命名（custom_title 为空）：当前标题是宿主 sessions.title（会随对话更新），
    // 不再是 jsonl 首句。旧 aiTitle/首句不能继续当候选——可能指向另一条会话。
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                    QStringLiteral("dispatch_titles2"));
        db.setDatabaseName(home + QStringLiteral("/workbuddy.db"));
        db.open();
        QSqlQuery q(db);
        q.exec("UPDATE sessions SET custom_title=NULL");
        db.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("dispatch_titles2"));
    {
        QString t;
        QStringList hints;
        check("findSession: 未重命名取宿主 sessions.title",
              SessionDispatch::findSession(home, sid, &path, &cwd, &t, nullptr,
                                          &hints) &&
                  t == QStringLiteral("自动标题") &&
                  hints == QStringList{QStringLiteral("自动标题")});
    }
    // 多次起标题：jsonl 里有多条 ai-title，当前是最后一条（宿主 title 与它一致）。
    // 早先的 aiTitle 不许再进 hints——本机真实数据里它正好是另一条会话的现名。
    {
        const QString sid2 =
            QStringLiteral("bbbbbbbb-cccc-4ddd-8eee-ffffffffffff");
        QFile f2(home + "/projects/D--repo/" + sid2 + ".jsonl");
        f2.open(QIODevice::WriteOnly | QIODevice::Text);
        f2.write(QStringLiteral(
                     R"({"type":"message","role":"user","sessionId":"%1","cwd":"D:/repo","content":[{"type":"input_text","text":"第一条"}]})")
                     .arg(sid2)
                     .toUtf8());
        f2.write("\n");
        f2.write(QStringLiteral(
                     R"({"type":"ai-title","sessionId":"%1","aiTitle":"旧 AI 标题"})")
                     .arg(sid2)
                     .toUtf8());
        f2.write("\n");
        f2.write(QStringLiteral(
                     R"({"type":"ai-title","sessionId":"%1","aiTitle":"最新 AI 标题"})")
                     .arg(sid2)
                     .toUtf8());
        f2.write("\n");
        f2.close();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(
                QStringLiteral("QSQLITE"), QStringLiteral("dispatch_titles3"));
            db.setDatabaseName(home + QStringLiteral("/workbuddy.db"));
            db.open();
            QSqlQuery i(db);
            i.prepare("INSERT INTO sessions VALUES(?,?,?)");
            i.addBindValue(sid2);
            i.addBindValue(QStringLiteral("最新 AI 标题"));
            i.addBindValue(QString());
            i.exec();
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("dispatch_titles3"));
        QString t;
        QStringList hints;
        check("findSession: 多次 ai-title 用宿主当前标题、旧名不进 hints",
              SessionDispatch::findSession(home, sid2, &path, &cwd, &t, nullptr,
                                          &hints) &&
                  t == QStringLiteral("最新 AI 标题") &&
                  hints == QStringList{QStringLiteral("最新 AI 标题")});
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(
                QStringLiteral("QSQLITE"), QStringLiteral("dispatch_titles4"));
            db.setDatabaseName(home + QStringLiteral("/workbuddy.db"));
            db.open();
            QSqlQuery q(db);
            q.exec(QStringLiteral("UPDATE sessions SET title=NULL, custom_title=NULL "
                                  "WHERE id='%1'").arg(sid2));
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("dispatch_titles4"));
        check("findSession: 宿主库无标题时退回 jsonl 最后一条 ai-title",
              SessionDispatch::findSession(home, sid2, &path, &cwd, &t) &&
                  t == QStringLiteral("最新 AI 标题"));
    }
    // 记录自报别的 id 不算目标会话（证明不了归属就不发）。
    QFile g(home + "/projects/D--repo/ffffffff-0000-4000-8000-000000000000.jsonl");
    g.open(QIODevice::WriteOnly | QIODevice::Text);
    g.write(QStringLiteral(
                R"({"type":"user","sessionId":"%1","message":{"content":"hi"}})")
                .arg(sid)
                .toUtf8());
    g.close();
    check("findSession: mismatched self-report refused",
          !SessionDispatch::findSession(home, "ffffffff-0000-4000-8000-000000000000",
                                        &path, &cwd));

    {
        QFile r(home + "/projects/D--repo/" + sid + ".jsonl");
        r.open(QIODevice::Append | QIODevice::Text);
        r.write(QStringLiteral(
                    R"({"type":"message","role":"assistant","content":[{"type":"output_text","text":"收到"}]})")
                    .toUtf8());
        r.write("\n");
        r.close();
        check("lastReply: WorkBuddy assistant output_text",
              SessionDispatch::lastReply(home, sid) == QStringLiteral("收到"));
        check("lastReply: unknown session empty",
              SessionDispatch::lastReply(home, "ffffffff-0000-4000-8000-000000000000")
                  .isEmpty());
    }

    SessionDispatch d;
    QString reason;
    check("dispatch: unsupported host refused without sending",
          !d.dispatch("Qoder CN.exe", sid, "", "task", &reason) &&
              reason.contains("未接"));
    check("dispatch: WorkBuddy unknown session refused (proof before send)",
          !d.dispatch("WorkBuddy.exe", sid, "", "task", &reason) &&
              reason.contains("证明不了"));
    check("dispatch: empty session refused",
          !d.dispatch("Qoder CN.exe", "", "", "task", &reason) &&
              reason.contains("未关联"));

    // —— DSH 插件通道：native 下发 → 插件轮询取件 → ack 回执（2026-11-07）——
    // 会话库是 zstd 多帧压缩 native 读不了：不在 dispatch() 里 findSession，
    // 归属守卫在插件侧（agents.get 命中才注入，拒绝走 ack 带原因）。
    check("plugin channel: DSH supported, configHome stays empty",
          SessionDispatch::supportsPluginChannel(
              QStringLiteral("DeepSeek Harness.exe")) &&
              !SessionDispatch::supportsPluginChannel(QStringLiteral("WorkBuddy.exe")) &&
              !SessionDispatch::supportsPluginChannel(QStringLiteral("ZCode.exe")) &&
              SessionDispatch::configHomeFor(QStringLiteral("DeepSeek Harness.exe"))
                  .isEmpty());
    // ZCode 回归（2026-11-18）：曾误入插件通道范围，dispatch() 插件分支在前，
    // ZCode 派发（会话 id sess_<uuid>）被 DSH 的 session-<uuid> 哨兵拦成
    // 「归属可疑」。代答范围不受影响。
    check("zcode routing: answer yes, plugin-dispatch no",
          SessionDispatch::supportsInlineAnswer(QStringLiteral("ZCode.exe")) &&
              SessionDispatch::supportsZcodeChannel(QStringLiteral("ZCode.exe")) &&
              !SessionDispatch::supportsPluginChannel(QStringLiteral("ZCode.exe")));
    {
        const QString dshSid =
            QStringLiteral("session-9c08421f-080c-4a79-9325-c23464226a62");
        QString rid;
        SessionDispatch dsh;
        bool receiptOk = false;
        QString failedWhy;
        QObject::connect(&dsh, &SessionDispatch::receipt,
                         [&](const QString &, const QString &exe,
                             const QString &sid, const QString &,
                             const QString &text) {
                             receiptOk = exe == QStringLiteral("DeepSeek Harness.exe") &&
                                         sid == dshSid &&
                                         text == QStringLiteral("探针指令");
                         });
        QObject::connect(&dsh, &SessionDispatch::failed,
                         [&](const QString &, const QString &why) { failedWhy = why; });

        check("plugin channel: bare uuid refused (id format sentinel)",
              !dsh.dispatch(QStringLiteral("DeepSeek Harness.exe"),
                            QStringLiteral("9c08421f-080c-4a79-9325-c23464226a62"),
                            QString(), QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("归属可疑")));
        check("plugin channel: accepted without session library",
              dsh.dispatch(QStringLiteral("DeepSeek Harness.exe"), dshSid,
                           QStringLiteral("D:/w"), QStringLiteral("探针指令"),
                           &reason, &rid));
        check("plugin channel: same-session in-flight refused",
              !dsh.dispatch(QStringLiteral("DeepSeek Harness.exe"), dshSid,
                            QString(), QStringLiteral("第二发"), &reason) &&
                  reason.contains(QStringLiteral("在途")));

        const QJsonArray taken = dsh.takePluginDispatches(
            QStringLiteral("DeepSeek Harness.exe"));
        check("plugin channel: take returns one item with fields",
              taken.size() == 1 &&
                  taken.at(0).toObject()
                          .value(QStringLiteral("dispatch_id"))
                          .toString() == rid &&
                  taken.at(0).toObject()
                          .value(QStringLiteral("session_id"))
                          .toString() == dshSid &&
                  taken.at(0).toObject().value(QStringLiteral("text")).toString() ==
                      QStringLiteral("探针指令"));
        check("plugin channel: take-once (handed items not re-sent)",
              dsh.takePluginDispatches(QStringLiteral("DeepSeek Harness.exe"))
                  .isEmpty());
        check("plugin channel: other exe takes nothing",
              dsh.takePluginDispatches(QStringLiteral("WorkBuddy.exe")).isEmpty());
        dsh.pluginAck(rid, true, QString());
        check("plugin channel: ack ok → receipt",
              receiptOk && failedWhy.isEmpty());

        bool gotFail = false;
        check("plugin channel: accepted again after receipt",
              dsh.dispatch(QStringLiteral("DeepSeek Harness.exe"), dshSid,
                           QString(), QStringLiteral("第二条"), &reason, &rid));
        QObject::connect(&dsh, &SessionDispatch::failed,
                         [&](const QString &, const QString &why) {
                             gotFail = true;
                             failedWhy = why;
                         });
        dsh.pluginAck(rid, false, QStringLiteral("会话不在活表"));
        check("plugin channel: ack failure → failed with plugin reason",
              gotFail && failedWhy == QStringLiteral("会话不在活表"));
        check("plugin channel: unknown dispatch id reported as not handled",
              !dsh.pluginAck(QStringLiteral("nonexistent"), true, QString()));
    }

    // —— OpenSquilla 插件通道：同款取件/ack，哨兵 agent: 前缀（2026-11-08）——
    // 桥在技能目录（pet-bridge），取件后 sessions.resolve 守卫 → 网关
    // sessions.send 注入；native 不读它的 SQLite 会话库。
    check("plugin channel: OpenSquilla supported, configHome stays empty",
          SessionDispatch::supportsPluginChannel(QStringLiteral("OpenSquilla.exe")) &&
              SessionDispatch::configHomeFor(QStringLiteral("OpenSquilla.exe"))
                  .isEmpty());
    {
        const QString osqSid = QStringLiteral("agent:main:webchat:probe0001");
        const QString dshSid2 =
            QStringLiteral("session-aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee");
        SessionDispatch mix;
        QString osqRid, dshRid;
        check("osq channel: bare uuid refused (id format sentinel)",
              !mix.dispatch(QStringLiteral("OpenSquilla.exe"),
                            QStringLiteral("09f054f8-2076-4553-ac71-76d06838dae6"),
                            QString(), QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("可疑")));
        check("osq channel: agent: key accepted",
              mix.dispatch(QStringLiteral("OpenSquilla.exe"), osqSid, QString(),
                           QStringLiteral("OSQ 指令"), &reason, &osqRid));
        check("dsh channel: session- key accepted alongside",
              mix.dispatch(QStringLiteral("DeepSeek Harness.exe"), dshSid2,
                           QString(), QStringLiteral("DSH 指令"), &reason, &dshRid));
        // 双宿主同在 Plugin 通道：取件必须按 exe 过滤，互不领走。
        const QJsonArray osqTaken =
            mix.takePluginDispatches(QStringLiteral("OpenSquilla.exe"));
        check("plugin channel: take filtered by exe (osq only)",
              osqTaken.size() == 1 &&
                  osqTaken.at(0).toObject()
                          .value(QStringLiteral("session_id")).toString() == osqSid &&
                  osqTaken.at(0).toObject()
                          .value(QStringLiteral("dispatch_id")).toString() == osqRid);
        const QJsonArray dshTaken =
            mix.takePluginDispatches(QStringLiteral("DeepSeek Harness.exe"));
        check("plugin channel: take filtered by exe (dsh only)",
              dshTaken.size() == 1 &&
                  dshTaken.at(0).toObject()
                          .value(QStringLiteral("session_id")).toString() == dshSid2);
        bool osqReceipt = false;
        QObject::connect(&mix, &SessionDispatch::receipt,
                         [&](const QString &, const QString &exe,
                             const QString &sid, const QString &, const QString &) {
                             osqReceipt =
                                 exe == QLatin1String("OpenSquilla.exe") && sid == osqSid;
                         });
        mix.pluginAck(osqRid, true, QString());
        check("osq channel: ack ok → receipt with OpenSquilla exe", osqReceipt);
        mix.pluginAck(dshRid, true, QString());
    }

    // —— OpenSquilla 选模型（2026-11-19）：取件带 model，native 按桥目录预检 ——
    {
        SessionDispatch md;
        md.setOsqModelsProvider([] {
            return QJsonArray{QJsonObject{
                {QStringLiteral("providerId"), QStringLiteral("tokenrhythm")},
                {QStringLiteral("models"),
                 QJsonArray{QStringLiteral("glm-5.1")}}}};
        });
        const QString sid = QStringLiteral("agent:main:webchat:mdl00001");
        QString rid;
        check("osq model: catalog hit accepted",
              md.dispatch(QStringLiteral("OpenSquilla.exe"), sid, QString(),
                          QStringLiteral("换模型派"), &reason, &rid,
                          QJsonObject{{QStringLiteral("providerId"),
                                       QStringLiteral("tokenrhythm")},
                                      {QStringLiteral("modelId"),
                                       QStringLiteral("glm-5.1")}}));
        const QJsonArray taken =
            md.takePluginDispatches(QStringLiteral("OpenSquilla.exe"));
        check("osq model: take carries model.modelId for the bridge",
              taken.size() == 1 &&
                  taken.at(0).toObject()
                      .value(QStringLiteral("model"))
                      .toObject()
                      .value(QStringLiteral("modelId"))
                      .toString() == QStringLiteral("glm-5.1"));
        // 目录外的模型在派发口就拒（网关 patch 不校验，拦不住会静默切错）。
        check("osq model: catalog miss refused at dispatch",
              !md.dispatch(QStringLiteral("OpenSquilla.exe"),
                           QStringLiteral("agent:main:webchat:mdl00002"),
                           QString(), QStringLiteral("瞎选"), &reason,
                           nullptr,
                           QJsonObject{{QStringLiteral("modelId"),
                                        QStringLiteral("nope-xyz")}}) &&
                  reason.contains(QStringLiteral("不在 OpenSquilla 目录")));
        // 不带 model 照常能派（零切换）。
        check("osq model: no override still dispatches",
              md.dispatch(QStringLiteral("OpenSquilla.exe"),
                          QStringLiteral("agent:main:webchat:mdl00003"),
                          QString(), QStringLiteral("不切"), &reason));
        // DSH 取件不受影响：不带 model 键。
        const QString dshSid =
            QStringLiteral("session-11111111-2222-4333-8444-555555555555");
        check("dsh channel ignores osq catalog",
              md.dispatch(QStringLiteral("DeepSeek Harness.exe"), dshSid,
                          QString(), QStringLiteral("DSH"), &reason));
        const QJsonArray dshTaken =
            md.takePluginDispatches(QStringLiteral("DeepSeek Harness.exe"));
        check("dsh take has no model key",
              dshTaken.size() == 1 &&
                  !dshTaken.at(0).toObject().contains(QStringLiteral("model")));
    }

    // —— ZCode 通道：app-server 协议（2026-11-08 探针定案）——
    // 会话索引 = ~/.zcode/cli/db/db.sqlite（只读）；守卫全在 native：会话缺失 /
    // 账号套餐模型 / 活动门。测试用 AGENTRMC_ZCODE_HOME 指到临时目录，自建
    // 同构 sqlite，不碰真实会话库。
    check("zcode channel: supported only for ZCode.exe",
          ZcodeDispatch::supports(QStringLiteral("ZCode.exe")) &&
              !ZcodeDispatch::supports(QStringLiteral("WorkBuddy.exe")) &&
              SessionDispatch::supportsZcodeChannel(QStringLiteral("ZCode.exe")) &&
              !SessionDispatch::supportsZcodeChannel(
                  QStringLiteral("WorkBuddy.exe")));
    // 桥有些宿主不带 raise（ZCode stop hook）：落卡前按显示名反查白名单
    // exe，否则卡上 agent_exe 为空，外壳派发行永远不亮。
    check("exeForDisplayName: ZCode backfill + unknown empty",
          AgentWindow::exeForDisplayName(QStringLiteral("ZCode")) ==
              QStringLiteral("ZCode.exe") &&
              AgentWindow::exeForDisplayName(QStringLiteral("DeepSeek Harness")) ==
                  QStringLiteral("DeepSeek Harness.exe") &&
              AgentWindow::exeForDisplayName(QStringLiteral("不存在宿主"))
                  .isEmpty());
    {
        qputenv("AGENTRMC_ZCODE_HOME",
                (dir.path() + QStringLiteral("/zc")).toUtf8());
        QDir().mkpath(dir.path() + QStringLiteral("/zc/cli/db"));
        const QString dbPath =
            dir.path() + QStringLiteral("/zc/cli/db/db.sqlite");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(
                QStringLiteral("QSQLITE"), QStringLiteral("test-db"));
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                q.exec(QStringLiteral(
                    "CREATE TABLE session (id TEXT, directory TEXT, "
                    "time_updated TEXT, time_deleted TEXT)"));
                q.exec(QStringLiteral(
                    "CREATE TABLE session_entry (session_id TEXT, type TEXT, "
                    "data TEXT)"));
                const QString zs =
                    QStringLiteral("11111111-2222-4333-8444-555555555555");
                const QString acctSid =
                    QStringLiteral("22222222-3333-4444-8555-666666666666");
                const QString recentSid =
                    QStringLiteral("33333333-4444-4555-8666-777777777777");
                // 个人供应商 + 老时间：守卫全过。
                q.prepare(QStringLiteral(
                    "INSERT INTO session VALUES (?, ?, ?, NULL)"));
                q.addBindValue(zs);
                q.addBindValue(QStringLiteral("D:/repo"));
                q.addBindValue(QStringLiteral("1000000000000"));
                q.exec();
                // 账号套餐模型。
                q.prepare(QStringLiteral(
                    "INSERT INTO session VALUES (?, ?, ?, NULL)"));
                q.addBindValue(acctSid);
                q.addBindValue(QStringLiteral("D:/repo"));
                q.addBindValue(QStringLiteral("1000000000000"));
                q.exec();
                // 刚活动过（活动门）。
                q.prepare(QStringLiteral(
                    "INSERT INTO session VALUES (?, ?, ?, NULL)"));
                q.addBindValue(recentSid);
                q.addBindValue(QStringLiteral("D:/repo"));
                q.addBindValue(QString::number(QDateTime::currentMSecsSinceEpoch()));
                q.exec();
                q.prepare(QStringLiteral(
                    "INSERT INTO session_entry VALUES (?, ?, ?)"));
                q.addBindValue(zs);
                q.addBindValue(QStringLiteral("runtime/model_selection"));
                q.addBindValue(QStringLiteral(
                    R"({"modelSelection":{"providerId":"p1","modelId":"m1","options":{"reasoningLevel":"max"}}})"));
                q.exec();
                q.prepare(QStringLiteral(
                    "INSERT INTO session_entry VALUES (?, ?, ?)"));
                q.addBindValue(acctSid);
                q.addBindValue(QStringLiteral("runtime/model_selection"));
                q.addBindValue(QStringLiteral(
                    R"({"modelSelection":{"providerId":"account:zai-start-plan","modelId":"GLM-5.3-Flash"}})"));
                q.exec();
                q.prepare(QStringLiteral(
                    "INSERT INTO session_entry VALUES (?, ?, ?)"));
                q.addBindValue(recentSid);
                q.addBindValue(QStringLiteral("runtime/model_selection"));
                q.addBindValue(QStringLiteral(
                    R"({"modelSelection":{"providerId":"p1","modelId":"m1"}})"));
                q.exec();
                // 已删除会话：不算归属。
                q.prepare(QStringLiteral(
                    "INSERT INTO session VALUES (?, ?, ?, ?)"));
                q.addBindValue(
                    QStringLiteral("44444444-5555-4666-8777-888888888888"));
                q.addBindValue(QStringLiteral("D:/repo"));
                q.addBindValue(QStringLiteral("1000000000000"));
                q.addBindValue(QStringLiteral("1000000001000"));
                q.exec();
                db.close();
            }
            QSqlDatabase::removeDatabase(QStringLiteral("test-db"));
        }

        // 个人供应商目录 hermetic fixture：v2/provider_config.json（桌面端与
        // CLI 共用的规则文件）。覆盖 group 过滤 / enabled 过滤 / 模型清单去重。
        QDir().mkpath(dir.path() + QStringLiteral("/zc/v2"));
        QFile provCfg(dir.path() + QStringLiteral("/zc/v2/provider_config.json"));
        provCfg.open(QIODevice::WriteOnly);
        provCfg.write(QStringLiteral(R"({
 "config": {"providerConfigRules": {"providerRules": [
  {"providerId": "prov-1", "providerName": "TestOne", "enabled": true,
   "config": {"group": "standard-personal",
              "personalModelIds": ["m1", "m2"], "modelOrder": ["m1"]}},
  {"providerId": "prov-2", "providerName": "TestTwo",
   "config": {"group": "standard-personal", "personalModelIds": []}},
  {"providerId": "prov-3", "providerName": "Disabled", "enabled": false,
   "config": {"group": "standard-personal", "personalModelIds": ["m3"]}},
  {"providerId": "account:zai-start-plan", "providerName": "Account",
   "config": {"group": "zai-family", "builtinModelIds": ["GLM-5.3-Flash"]}}
 ]}}}
)").toUtf8());
        provCfg.close();

        const QString zs =
            QStringLiteral("11111111-2222-4333-8444-555555555555");
        const QString acctSid =
            QStringLiteral("22222222-3333-4444-8555-666666666666");
        QString zdir;
        QJsonObject sel;
        qint64 ztime = 0;
        check("zcode sessionRecord: hit with model",
              ZcodeDispatch::sessionRecord(zs, &zdir, &sel, &ztime) &&
                  zdir == QStringLiteral("D:/repo") &&
                  sel.value(QStringLiteral("modelId")).toString() ==
                      QStringLiteral("m1") &&
                  sel.value(QStringLiteral("options"))
                          .toObject()
                          .value(QStringLiteral("reasoningLevel"))
                          .toString() == QStringLiteral("max"));
        check("zcode sessionRecord: unknown id refused",
              !ZcodeDispatch::sessionRecord(
                  QStringLiteral("99999999-0000-4000-8000-000000000000"),
                  &zdir, &sel, &ztime));

        // —— 个人供应商目录 + override 校验（2026-11-18 模型门软化）——
        const QJsonArray catalog = ZcodeDispatch::personalProviderCatalog();
        bool cat1 = false, cat2 = false, noDisabled = true, noAccount = true;
        for (const QJsonValue &v : catalog) {
            const QJsonObject p = v.toObject();
            const QString pid = p.value(QStringLiteral("providerId")).toString();
            if (pid == QStringLiteral("prov-1")) {
                cat1 = p.value(QStringLiteral("name")).toString() ==
                           QStringLiteral("TestOne") &&
                       p.value(QStringLiteral("models")).toArray().size() == 2;
            } else if (pid == QStringLiteral("prov-2")) {
                cat2 = p.value(QStringLiteral("models")).toArray().isEmpty();
            } else if (pid == QStringLiteral("prov-3")) {
                noDisabled = false;
            } else if (pid.startsWith(QStringLiteral("account:"))) {
                noAccount = false;
            }
        }
        check("zcode catalog: parse/filter/dedup provider rules",
              cat1 && cat2 && noDisabled && noAccount && catalog.size() == 2);
        check("zcode personalModelAllowed: hit / miss / empty-list / disabled",
              ZcodeDispatch::personalModelAllowed(QStringLiteral("prov-1"),
                                                  QStringLiteral("m1")) &&
              !ZcodeDispatch::personalModelAllowed(QStringLiteral("prov-1"),
                                                   QStringLiteral("m3")) &&
              ZcodeDispatch::personalModelAllowed(QStringLiteral("prov-2"),
                                                  QStringLiteral("any-model")) &&
              !ZcodeDispatch::personalModelAllowed(QStringLiteral("prov-3"),
                                                   QStringLiteral("m3")) &&
              !ZcodeDispatch::personalModelAllowed(QStringLiteral("nope"),
                                                   QStringLiteral("m1")) &&
              !ZcodeDispatch::personalModelAllowed(QString(),
                                                   QStringLiteral("m1")));

        SessionDispatch zd;
        check("zcode dispatch: unknown session refused (proof before send)",
              !zd.dispatch(QStringLiteral("ZCode.exe"),
                           QStringLiteral("99999999-0000-4000-8000-000000000000"),
                           QString(), QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("证明不了")));
        // 真机卡上的 id 是 sess_<uuid>（会话库 session.id 原样存前缀）：
        // 必须落进 Zcode 通道按「不在会话库」拒，绝不能撞 DSH 的
        // session-<uuid> 哨兵报「归属可疑」（2026-11-18 回归）。
        check("zcode dispatch: sess_ id routes to zcode channel, not DSH sentinel",
              !zd.dispatch(QStringLiteral("ZCode.exe"),
                           QStringLiteral("sess_99999999-0000-4000-8000-000000000000"),
                           QString(), QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("证明不了")) &&
                  !reason.contains(QStringLiteral("归属可疑")));
        check("zcode dispatch: account-plan model refused",
              !zd.dispatch(QStringLiteral("ZCode.exe"), acctSid, QString(),
                           QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("账号套餐模型")));
        // 刚活动过：活动门拦（可能正在跑）。
        check("zcode dispatch: activity guard",
              !zd.dispatch(QStringLiteral("ZCode.exe"),
                           QStringLiteral("33333333-4444-4555-8666-777777777777"),
                           QString(), QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("仍有写入")));
        // 个人供应商 + 老会话：守卫全过，走到 exe 解析。AGENTRMC_ZCODE_EXE
        // 指到不存在的路径 → 拒在「找不到入口」，不真 spawn。
        qputenv("AGENTRMC_ZCODE_EXE",
                (dir.path() + QStringLiteral("/no/ZCode.exe")).toUtf8());
        check("zcode dispatch: stale session passes guards, fails on exe",
              !zd.dispatch(QStringLiteral("ZCode.exe"), zs, QString(),
                           QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("app-server 入口")));
        // 重启桌面与派发共用 exe 解析：override 优先；路径不存在时干净拒绝，
        // 绝不真的 taskkill（测试机上跑着真 ZCode）。
        check("zcode restart: exe override honored",
              ZcodeDispatch::zcodeExeFromRegistry() ==
                  dir.path() + QStringLiteral("/no/ZCode.exe"));
        QString restartError;
        check("zcode restart: missing exe refused without killing",
              !ZcodeDispatch::restartDesktop(&restartError) &&
                  restartError.contains(QStringLiteral("找不到")));

        // —— override 派发（2026-11-18 模型门软化）——
        // 账号套餐会话带合法 override：模型门放行（reasoningLevel 保留会话原
        // 值），守卫走完拒在 exe 入口（AGENTRMC_ZCODE_EXE 指到不存在路径），
        // 证明的是「门过了」而不是真 spawn。
        SessionDispatch zo;
        check("zcode override: account session + valid override passes gate",
              !zo.dispatch(QStringLiteral("ZCode.exe"), acctSid, QString(),
                           QStringLiteral("task"), &reason,
                           nullptr,
                           QJsonObject{{QStringLiteral("providerId"),
                                        QStringLiteral("prov-1")},
                                       {QStringLiteral("modelId"),
                                        QStringLiteral("m1")}}) &&
                  reason.contains(QStringLiteral("app-server 入口")));
        check("zcode override: unknown model refused by catalog",
              !zo.dispatch(QStringLiteral("ZCode.exe"), acctSid, QString(),
                           QStringLiteral("task"), &reason,
                           nullptr,
                           QJsonObject{{QStringLiteral("providerId"),
                                        QStringLiteral("prov-1")},
                                       {QStringLiteral("modelId"),
                                        QStringLiteral("nope")}}) &&
                  reason.contains(QStringLiteral("个人供应商清单")));
        check("zcode override: incomplete selection refused",
              !zo.dispatch(QStringLiteral("ZCode.exe"), acctSid, QString(),
                           QStringLiteral("task"), &reason,
                           nullptr,
                           QJsonObject{{QStringLiteral("modelId"),
                                        QStringLiteral("m1")}}) &&
                  reason.contains(QStringLiteral("不完整")));
        // 个人供应商会话不带 override：会话当前值直接用（零切换），同样过门。
        check("zcode override: personal session without override passes gate",
              !zo.dispatch(QStringLiteral("ZCode.exe"), zs, QString(),
                           QStringLiteral("task"), &reason) &&
                  reason.contains(QStringLiteral("app-server 入口")));
        qunsetenv("AGENTRMC_ZCODE_EXE");
        qunsetenv("AGENTRMC_ZCODE_HOME");
    }

    // —— ZCode app-server 状态机：真 node 跑 mock 服务端（不碰真实会话）——
    // mock = 临时目录里的 ZCode.exe（node.exe 副本）+ resources/glm/zcode.cjs。
    // 覆盖三条审查实测的漏洞：首条正文当完成、交互请求被 -32000 吞、轮询重置
    // 阶段时钟导致超时不触发。
    {
        const QString node = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (node.isEmpty()) {
            std::printf("SKIP zcode mock: node not found on PATH\n");
        } else {
            // 从 ZCode 会话里跑测试时宿主会注入 ZCODE_BUILTIN_PROVIDER_CONFIG_FILE，
            // 不清掉的话「注入」断言测的是继承值而不是 spawn 逻辑。
            const QByteArray providerEnvKey =
                QByteArrayLiteral("ZCODE_BUILTIN_PROVIDER_CONFIG_FILE");
            const QByteArray savedProviderEnv = qgetenv(providerEnvKey.constData());
            qunsetenv(providerEnvKey.constData());
            const auto waitUntil = [](const std::function<bool()> &pred, int ms) {
                QElapsedTimer t;
                t.start();
                while (!pred() && t.elapsed() < ms) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                    QThread::msleep(5);
                }
                return pred();
            };
            const auto runMock = [&](const QString &mode, bool *turnOk,
                                     bool *interactionDenied, bool *interactionDeclined,
                                     bool *skippedOnce, bool *persistTimedOut,
                                     bool *notTruncated, int *msgPolls,
                                     bool *authAnswered = nullptr,
                                     QString *failWhyOut = nullptr,
                                     bool *providerEnvOk = nullptr,
                                     QString *setModelSeen = nullptr) {
                QTemporaryDir ztmp;
                const QString root = ztmp.path();
                const QString exe = root + QStringLiteral("/ZCode.exe");
                const QString cjsDir = root + QStringLiteral("/resources/glm");
                QDir().mkpath(cjsDir);
                *turnOk = *interactionDenied = *interactionDeclined = false;
                *skippedOnce = *persistTimedOut = *notTruncated = false;
                *msgPolls = 0;
                if (authAnswered != nullptr) {
                    *authAnswered = false;
                }
                if (!QFile::copy(node, exe)) {
                    std::printf("SKIP zcode mock: cannot copy node.exe\n");
                    return;
                }
                QFile scenario(cjsDir + QStringLiteral("/scenario.json"));
                scenario.open(QIODevice::WriteOnly);
                scenario.write(QStringLiteral(R"({"mode":"%1"})").arg(mode).toUtf8());
                scenario.close();
                // 桌面端自带内置供应商配置（resources/config/provider/）：
                // spawn 必须经 ZCODE_BUILTIN_PROVIDER_CONFIG_FILE 指给 CLI。
                const QString providerDir =
                    root + QStringLiteral("/resources/config/provider");
                QDir().mkpath(providerDir);
                QFile providerCfg(providerDir +
                                  QStringLiteral("/zcode-builtin.json"));
                providerCfg.open(QIODevice::WriteOnly);
                providerCfg.write("{\"schemaVersion\":1,\"revision\":1,\"config\":{}}");
                providerCfg.close();
                QFile mock(cjsDir + QStringLiteral("/zcode.cjs"));
                mock.open(QIODevice::WriteOnly);
                mock.write(QStringLiteral(R"JS(
const fs = require('fs');
const path = require('path');
const dir = __dirname;
const scenario = JSON.parse(fs.readFileSync(path.join(dir, 'scenario.json'), 'utf8'));
fs.writeFileSync(path.join(dir, 'provider-env.txt'),
                 process.env.ZCODE_BUILTIN_PROVIDER_CONFIG_FILE || '');
let msgPolls = 0, evPolls = 0, interactionsSent = false;
function out(o) { process.stdout.write(JSON.stringify(o) + '\n'); }
function result(id, r) { out({ id: id, result: r }); }
if (scenario.mode === 'early-exit') {
  // 模拟 2026-11-09 实测死法：storage ready 已发出，resume 之前进程退出，
  // stderr 留死因（真实案例是 'Protocol input closed'，exit code 非零）。
  out({ method: 'startup/storageState', params: { phase: 'ready' } });
  process.stderr.write('Error: Protocol input closed\n');
  setTimeout(() => process.exit(3), 150);
} else {
out({ method: 'startup/storageState', params: { phase: 'ready' } });
}
process.stdin.setEncoding('utf8');
let buf = '';
process.stdin.on('data', (chunk) => {
  buf += chunk;
  for (;;) {
    const nl = buf.indexOf('\n');
    if (nl < 0) break;
    const line = buf.slice(0, nl); buf = buf.slice(nl + 1);
    if (!line.trim()) continue;
    const f = JSON.parse(line);
    if (f.method === undefined) {
      if (f.id === 501 || f.id === 502 || f.id === 503) {
        fs.appendFileSync(path.join(dir, 'interactions.jsonl'), JSON.stringify(f) + '\n');
      }
      continue;
    }
    if (f.method === 'session/resume') {
      if (scenario.mode === 'early-exit') { continue; }  // 不应答，等退出
      result(f.id, { sessionId: 'mock' }); continue;
    }
    if (f.method === 'session/send') { result(f.id, {}); continue; }
    if (f.method === 'session/setModel') {
      // override 派发的收尾恢复：记录参数供断言（应答成功/失败都算完成）。
      fs.appendFileSync(path.join(dir, 'setmodel.jsonl'),
                        JSON.stringify(f.params) + '\n');
      result(f.id, {});
      continue;
    }
    if (f.method === 'session/messages') {
      msgPolls += 1;
      fs.writeFileSync(path.join(dir, 'msgpolls.txt'), String(msgPolls));
      if (scenario.mode === 'no-persist') { result(f.id, { messages: [] }); continue; }
      result(f.id, { messages: [
        { info: { role: 'user' }, parts: [{ type: 'text', text: '派发探针任务' }] },
        { info: { role: 'assistant' }, parts: [{ type: 'text', text: '我先检查一下' }] },
      ] });
      continue;
    }
    if (f.method === 'session/events') {
      if (f.params && f.params.afterSeq !== undefined) {
        evPolls += 1;
        fs.writeFileSync(path.join(dir, 'evpolls.txt'), String(evPolls));
        if (scenario.mode === 'interaction' && !interactionsSent) {
          interactionsSent = true;
          out({ id: 501, method: 'interaction/requestPermission', params: {
            sessionId: 'mock', requestId: 'r1', toolCallId: 'c1', toolName: 'Bash',
            riskLevel: 'high', reason: 'run tests', input: {},
            options: [{ optionId: 'allow', kind: 'allow_once', name: 'Allow',
                        response: { decision: 'allow' } }] } });
          out({ id: 502, method: 'interaction/requestUserInput', params: {
            sessionId: 'mock', requestId: 'r2', prompt: 'which?', questions: [] } });
        }
        if (scenario.mode === 'official-auth' && !interactionsSent) {
          interactionsSent = true;
          out({ id: 503, method: 'interaction/requestOfficialMcpAuthHeaders', params: {
            mcpKey: 'image_search', pluginId: 'image-search',
            requestId: 'official-mcp-auth:1', targetOrigin: 'https://example.invalid',
            workspace: { workspaceKey: 'mock', workspacePath: 'mock' } } });
        }
        if (evPolls === 1) {
          result(f.id, { events: [
            { seq: 8, type: 'turn.started', turnId: 't1', payload: { input: 'task' } },
            { seq: 9, type: 'message.upserted', turnId: 't1', payload: {} },
          ] });
        } else {
          result(f.id, { events: [
            { seq: 10, type: 'turn.completed', turnId: 't1',
              payload: { response: '最终答复：完成' } },
          ] });
        }
        continue;
      }
      result(f.id, { events: [{ seq: 7, type: 'message.upserted', payload: {} }] });
      continue;
    }
    result(f.id, {});
  }
});
process.stdin.on('end', () => process.exit(0));
)JS").toUtf8());
                mock.close();
                qputenv("AGENTRMC_ZCODE_TIME_SCALE", "0.02");
                ZcodeDispatch zd;
                QString reply;
                QString failWhy;
                int skipped = 0;
                QObject::connect(&zd, &ZcodeDispatch::turnFinished,
                                 [&](const QString &, const QString &text) {
                                     reply = text;
                                 });
                QObject::connect(&zd, &ZcodeDispatch::failed,
                                 [&](const QString &, const QString &why) {
                                     failWhy = why;
                                 });
                QObject::connect(&zd, &ZcodeDispatch::interactionSkipped,
                                 [&](const QString &, const QString &) { ++skipped; });
                ZcodeDispatch::Job job;
                job.dispatchId = QStringLiteral("mock-dispatch");
                job.sessionId = QStringLiteral("mock-session");
                job.text = QStringLiteral("派发探针任务");
                job.modelSelection = QJsonObject{{QStringLiteral("providerId"),
                                                  QStringLiteral("mock")}};
                // 带 override 跑默认场景：turn 终态后必须把原模型 setModel
                // 恢复回去（send 的 modelSelection 会写回会话库）。
                job.restoreSelection = QJsonObject{
                    {QStringLiteral("providerId"),
                     QStringLiteral("mock-original")},
                    {QStringLiteral("modelId"), QStringLiteral("m0")}};
                job.zcodeExe = exe;
                zd.start(job);
                const bool finished = waitUntil(
                    [&] { return !reply.isEmpty() || !failWhy.isEmpty(); }, 8000);
                if (!finished) {
                    failWhy = QStringLiteral("mock 8s 内无终态");
                }
                if (!failWhy.isEmpty() && !persistTimedOut) {
                    std::printf("  mock[%s] reason=%s\n", mode.toUtf8().constData(),
                                failWhy.toUtf8().constData());
                }
                *turnOk = failWhy.isEmpty();
                *persistTimedOut = failWhy.contains(QStringLiteral("落库确认超时"));
                *notTruncated = reply == QStringLiteral("最终答复：完成");
                QFile polls(cjsDir + QStringLiteral("/msgpolls.txt"));
                if (polls.open(QIODevice::ReadOnly)) {
                    *msgPolls = polls.readAll().toInt();
                }
                if (providerEnvOk != nullptr) {
                    QFile envSeen(cjsDir + QStringLiteral("/provider-env.txt"));
                    *providerEnvOk =
                        envSeen.open(QIODevice::ReadOnly) &&
                        QString::fromUtf8(envSeen.readAll()) ==
                            providerDir + QStringLiteral("/zcode-builtin.json");
                }
                if (setModelSeen != nullptr) {
                    QFile sm(cjsDir + QStringLiteral("/setmodel.jsonl"));
                    *setModelSeen = sm.open(QIODevice::ReadOnly)
                                        ? QString::fromUtf8(sm.readAll())
                                        : QString();
                }
                QFile interactions(cjsDir + QStringLiteral("/interactions.jsonl"));
                if (interactions.open(QIODevice::ReadOnly)) {
                    for (const QByteArray &line : interactions.readAll().split('\n')) {
                        const QJsonObject f = QJsonDocument::fromJson(line).object();
                        const QJsonObject res = f.value(QStringLiteral("result")).toObject();
                        if (f.value(QStringLiteral("id")).toInt() == 501 &&
                            res.value(QStringLiteral("decision")).toString() ==
                                QStringLiteral("deny")) {
                            *interactionDenied = true;
                        }
                        if (f.value(QStringLiteral("id")).toInt() == 502 &&
                            res.value(QStringLiteral("action")).toString() ==
                                QStringLiteral("decline")) {
                            *interactionDeclined = true;
                        }
                        if (authAnswered != nullptr &&
                            f.value(QStringLiteral("id")).toInt() == 503 &&
                            res.contains(QStringLiteral("ok")) &&
                            !res.value(QStringLiteral("ok")).toBool() &&
                            res.value(QStringLiteral("reason")).toString() ==
                                QStringLiteral("official_auth_unavailable")) {
                            *authAnswered = true;
                        }
                    }
                }
                *skippedOnce = skipped == 1;
                if (failWhyOut != nullptr) {
                    *failWhyOut = failWhy;
                }
                qunsetenv("AGENTRMC_ZCODE_TIME_SCALE");
            };

            bool turnOk = false, denied = false, declined = false, skipped = false;
            bool timedOut = false, notTruncated = false;
            int msgPolls = 0;
            bool providerEnvOk = false;
            QString setModelSeen;
            runMock(QStringLiteral("turn"), &turnOk, &denied, &declined, &skipped,
                    &timedOut, &notTruncated, &msgPolls, nullptr, nullptr,
                    &providerEnvOk, &setModelSeen);
            check("zcode mock: turn.completed carries the final reply",
                  turnOk && notTruncated);
            check("zcode mock: intermediate assistant text does not finish the turn",
                  turnOk && notTruncated && msgPolls >= 1);
            // override 派发收尾：turn 完成后必须把原模型恢复回去（setModel 到位
            // 且是 restoreSelection 的原值，不是发出去的 override）。
            check("zcode mock: override dispatch restores original model",
                  turnOk && setModelSeen.contains(QStringLiteral("mock-original")) &&
                      setModelSeen.contains(QStringLiteral("m0")));
            // CLI 形态两个死路径找不到内置配置就 exit=1：spawn 必须注入
            // ZCODE_BUILTIN_PROVIDER_CONFIG_FILE 指向桌面端自带的那份。
            check("zcode mock: spawn injects builtin provider config env",
                  providerEnvOk);

            runMock(QStringLiteral("interaction"), &turnOk, &denied, &declined,
                    &skipped, &timedOut, &notTruncated, &msgPolls);
            check("zcode mock: permission request answered with explicit deny",
                  denied);
            check("zcode mock: user-input request answered with explicit decline",
                  declined);
            check("zcode mock: interaction noticed exactly once", skipped);

            runMock(QStringLiteral("no-persist"), &turnOk, &denied, &declined,
                    &skipped, &timedOut, &notTruncated, &msgPolls);
            check("zcode mock: persist timeout still fires while polling",
                  timedOut && msgPolls >= 3);

            // 提前退出必须带死因：阶段 + exit code + stderr 最后一行。
            // 2026-11-09 实测「ZCode app-server 提前退出」一句话没法定位。
            QString earlyWhy;
            runMock(QStringLiteral("early-exit"), &turnOk, &denied, &declined,
                    &skipped, &timedOut, &notTruncated, &msgPolls, nullptr,
                    &earlyWhy);
            check("zcode mock: early exit reports stage, code and stderr cause",
                  !turnOk && earlyWhy.contains(QStringLiteral("提前退出")) &&
                      earlyWhy.contains(QStringLiteral("exit=3")) &&
                      earlyWhy.contains(QStringLiteral("Protocol input closed")));

            // 官方 MCP 鉴权头请求：按协议回 ok:false + 枚举原因，不回 -32000。
            bool authAnswered = false;
            runMock(QStringLiteral("official-auth"), &turnOk, &denied, &declined,
                    &skipped, &timedOut, &notTruncated, &msgPolls, &authAnswered);
            check("zcode mock: official MCP auth answered with typed refusal",
                  turnOk && authAnswered);
            if (!savedProviderEnv.isEmpty()) {
                qputenv(providerEnvKey.constData(), savedProviderEnv);
            }
        }
    }

    // —— 会话控制通道（停止 / 插话，2026-11-20）——
    // 排的是「动这一轮」的活：stop → agent.cancel，steer → agent.steer。这里只
    // 验原生侧队列语义（取件一次、同会话不重复排、ack 收场、失败带原因），
    // 插件侧执行在 plugin.test.js 里验。
    {
        SessionDispatch ctl;
        int doneCount = 0;
        int failedCount = 0;
        QString lastAction;
        QString lastFailReason;
        QObject::connect(
            &ctl, &SessionDispatch::controlDone,
            [&](const QString &, const QString &, const QString &,
                const QString &action) {
                ++doneCount;
                lastAction = action;
            });
        QObject::connect(
            &ctl, &SessionDispatch::controlFailed,
            [&](const QString &, const QString &, const QString &,
                const QString &, const QString &reasonText) {
                ++failedCount;
                lastFailReason = reasonText;
            });
        const QString dshExe = QStringLiteral("DeepSeek Harness.exe");
        const QString ctlSid =
            QStringLiteral("session-12345678-90ab-4cde-8f01-234567890abc");
        QString reason;
        QString ctlId;
        check("control: 非插件宿主拒绝",
              !ctl.control(QStringLiteral("WorkBuddy.exe"), ctlSid,
                           QStringLiteral("stop"), QString(), &reason, &ctlId));
        check("control: 不认识的动作拒绝",
              !ctl.control(dshExe, ctlSid, QStringLiteral("explode"), QString(),
                           &reason, &ctlId));
        check("control: steer 空正文拒绝",
              !ctl.control(dshExe, ctlSid, QStringLiteral("steer"),
                           QStringLiteral("   "), &reason, &ctlId));
        check("control: stop 入队并给 id",
              ctl.control(dshExe, ctlSid, QStringLiteral("stop"), QString(),
                          &reason, &ctlId) &&
                  !ctlId.isEmpty());
        {
            QString again;
            QString againId;
            check("control: 同会话连点不重复排队",
                  !ctl.control(dshExe, ctlSid, QStringLiteral("stop"),
                               QString(), &again, &againId));
        }
        {
            const QJsonArray taken = ctl.takeControls(dshExe);
            const QJsonObject item = taken.isEmpty() ? QJsonObject{}
                                                     : taken.at(0).toObject();
            check("control: 取件带 action / session_id",
                  taken.size() == 1 &&
                      item.value(QStringLiteral("action")).toString() ==
                          QStringLiteral("stop") &&
                      item.value(QStringLiteral("session_id")).toString() ==
                          ctlSid);
            check("control: 取件一次，不重复下发",
                  ctl.takeControls(dshExe).isEmpty());
            check("control: 别的 exe 取不到别家的件",
                  ctl.takeControls(QStringLiteral("OpenSquilla.exe")).isEmpty());
        }
        check("control: 不认识的 id ack 回 false（要回 404）",
              !ctl.controlAck(QStringLiteral("no-such-id"), true, QString()));
        check("control: ack ok → controlDone（停止收场）",
              ctl.controlAck(ctlId, true, QString()) && doneCount == 1 &&
                  lastAction == QStringLiteral("stop"));
        check("control: 重复 ack 不算成功",
              !ctl.controlAck(ctlId, true, QString()));
        {
            QString steerReason;
            QString steerId;
            check("control: steer 入队",
                  ctl.control(dshExe, ctlSid, QStringLiteral("steer"),
                              QStringLiteral("插一句就走"), &steerReason,
                              &steerId));
            const QJsonArray taken = ctl.takeControls(dshExe);
            const QJsonObject item = taken.isEmpty() ? QJsonObject{}
                                                     : taken.at(0).toObject();
            check("control: steer 取件带正文",
                  taken.size() == 1 &&
                      item.value(QStringLiteral("text")).toString() ==
                          QStringLiteral("插一句就走"));
            check("control: ack false → controlFailed 带原因",
                  ctl.controlAck(steerId, false,
                                 QStringLiteral("这一轮已经跑完了")) &&
                      failedCount == 1 &&
                      lastFailReason == QStringLiteral("这一轮已经跑完了"));
        }
    }

    // —— 会话级换模型（2026-11-21）：第三条独立队列 ——
    // 派发＝新的一轮，控制＝动这一轮，换模型＝改「下一轮用谁」。这里验原生侧
    // 队列语义；插件侧执行（agent.model.select）在 plugin.test.js 里验。
    {
        SessionDispatch mdl;
        int doneCount = 0;
        int failedCount = 0;
        QString lastProvider;
        QString lastModel;
        QString lastFailReason;
        QObject::connect(&mdl, &SessionDispatch::modelDone,
                         [&](const QString &, const QString &, const QString &,
                             const QString &provider, const QString &model) {
                             ++doneCount;
                             lastProvider = provider;
                             lastModel = model;
                         });
        QObject::connect(&mdl, &SessionDispatch::modelFailed,
                         [&](const QString &, const QString &, const QString &,
                             const QString &, const QString &,
                             const QString &reasonText) {
                             ++failedCount;
                             lastFailReason = reasonText;
                         });
        const QString dshExe = QStringLiteral("DeepSeek Harness.exe");
        const QString mdlSid =
            QStringLiteral("session-abcdef01-2345-4678-9abc-def012345678");
        const QJsonObject sel{
            {QStringLiteral("providerId"), QStringLiteral("tr")},
            {QStringLiteral("modelId"), QStringLiteral("glm-5.3-flash")},
            {QStringLiteral("options"),
             QJsonObject{{QStringLiteral("reasoningLevel"),
                          QStringLiteral("high")}}}};
        QString reason;
        QString modelId;
        check("model: 非插件宿主拒绝",
              !mdl.switchModel(QStringLiteral("WorkBuddy.exe"), mdlSid, sel,
                               &reason, &modelId));
        check("model: 缺 providerId/modelId 拒绝",
              !mdl.switchModel(dshExe, mdlSid,
                               QJsonObject{{QStringLiteral("providerId"),
                                            QStringLiteral("tr")}},
                               &reason, &modelId) &&
                  reason.contains(QStringLiteral("缺字段")));
        check("model: 空会话拒绝",
              !mdl.switchModel(dshExe, QString(), sel, &reason, &modelId));
        check("model: 入队并给 id",
              mdl.switchModel(dshExe, mdlSid, sel, &reason, &modelId) &&
                  !modelId.isEmpty());
        {
            QString again;
            QString againId;
            check("model: 同会话连点不重复排队",
                  !mdl.switchModel(dshExe, mdlSid, sel, &again, &againId));
        }
        {
            const QJsonArray taken = mdl.takeModels(dshExe);
            const QJsonObject item =
                taken.isEmpty() ? QJsonObject{} : taken.at(0).toObject();
            check("model: 取件带 providerId/modelId/options",
                  taken.size() == 1 &&
                      item.value(QStringLiteral("providerId")).toString() ==
                          QStringLiteral("tr") &&
                      item.value(QStringLiteral("modelId")).toString() ==
                          QStringLiteral("glm-5.3-flash") &&
                      item.value(QStringLiteral("options"))
                              .toObject()
                              .value(QStringLiteral("reasoningLevel"))
                              .toString() == QStringLiteral("high") &&
                      item.value(QStringLiteral("session_id")).toString() ==
                          mdlSid);
            check("model: 取件一次，不重复下发",
                  mdl.takeModels(dshExe).isEmpty());
            check("model: 别的 exe 取不到别家的件",
                  mdl.takeModels(QStringLiteral("OpenSquilla.exe")).isEmpty());
            check("model: 与 control 队列互不串件",
                  mdl.takeControls(dshExe).isEmpty());
        }
        check("model: 不认识的 id ack 回 false（要回 404）",
              !mdl.modelAck(QStringLiteral("no-such-id"), true, QString()));
        check("model: ack ok → modelDone 带 provider/model",
              mdl.modelAck(modelId, true, QString()) && doneCount == 1 &&
                  lastProvider == QStringLiteral("tr") &&
                  lastModel == QStringLiteral("glm-5.3-flash"));
        check("model: 重复 ack 不算成功",
              !mdl.modelAck(modelId, true, QString()));
        {
            QString why;
            QString secondId;
            const QJsonObject other{
                {QStringLiteral("providerId"), QStringLiteral("magpie")},
                {QStringLiteral("modelId"),
                 QStringLiteral("trae-cn/deepseek-v4.1-flash-max")}};
            check("model: 第二条（无 options）入队",
                  mdl.switchModel(dshExe, mdlSid, other, &why, &secondId));
            const QJsonArray taken = mdl.takeModels(dshExe);
            const QJsonObject item =
                taken.isEmpty() ? QJsonObject{} : taken.at(0).toObject();
            check("model: 无 options 时不带 options 键",
                  taken.size() == 1 &&
                      !item.contains(QStringLiteral("options")));
            check("model: ack false → modelFailed 带原因",
                  mdl.modelAck(secondId, false,
                               QStringLiteral("会话没在 DSH 里打开")) &&
                      failedCount == 1 &&
                      lastFailReason == QStringLiteral("会话没在 DSH 里打开"));
        }
    }

    // —— DSH 派发带 override（2026-11-21 修静默丢弃）——
    // 以前只有 osq 分支存 override，DSH 的会被丢掉：页面选了模型、派发照发、
    // 模型没换。现在同款预检 + 同款下发（插件侧「先切后注入」）。
    {
        SessionDispatch dd;
        dd.setDshModelsProvider([] {
            return QJsonArray{QJsonObject{
                {QStringLiteral("providerId"), QStringLiteral("tr")},
                {QStringLiteral("models"),
                 QJsonArray{QStringLiteral("glm-5.3-flash")}}}};
        });
        const QString sid =
            QStringLiteral("session-11111111-2222-4333-8444-555555555555");
        QString why;
        check("dsh model: 目录命中可派",
              dd.dispatch(QStringLiteral("DeepSeek Harness.exe"), sid, QString(),
                          QStringLiteral("换模型派"), &why, nullptr,
                          QJsonObject{{QStringLiteral("providerId"),
                                       QStringLiteral("tr")},
                                      {QStringLiteral("modelId"),
                                       QStringLiteral("glm-5.3-flash")}}));
        const QJsonArray taken =
            dd.takePluginDispatches(QStringLiteral("DeepSeek Harness.exe"));
        check("dsh model: 取件带 model（不再静默丢弃）",
              taken.size() == 1 &&
                  taken.at(0).toObject()
                          .value(QStringLiteral("model"))
                          .toObject()
                          .value(QStringLiteral("modelId"))
                          .toString() == QStringLiteral("glm-5.3-flash"));
        dd.pluginAck(taken.isEmpty() ? QString()
                                     : taken.at(0).toObject()
                                           .value(QStringLiteral("dispatch_id"))
                                           .toString(),
                     true, QString());
        check("dsh model: 目录外的模型在派发口就拒",
              !dd.dispatch(QStringLiteral("DeepSeek Harness.exe"),
                           QStringLiteral(
                               "session-22222222-3333-4444-8555-666666666666"),
                           QString(), QStringLiteral("瞎选"), &why, nullptr,
                           QJsonObject{{QStringLiteral("providerId"),
                                        QStringLiteral("tr")},
                                       {QStringLiteral("modelId"),
                                        QStringLiteral("nope-xyz")}}) &&
                  why.contains(QStringLiteral("不在")));
        // 目录没推来（插件旧版/没连上）时不拦：交给插件取件后拒并带原因。
        {
            SessionDispatch blind;
            check("dsh model: 没有目录时不拦（交给插件拒）",
                  blind.dispatch(QStringLiteral("DeepSeek Harness.exe"),
                                 sid, QString(), QStringLiteral("盲派"), &why,
                                 nullptr,
                                 QJsonObject{{QStringLiteral("providerId"),
                                              QStringLiteral("tr")},
                                             {QStringLiteral("modelId"),
                                              QStringLiteral("whatever")}}));
            const QJsonArray items =
                blind.takePluginDispatches(QStringLiteral("DeepSeek Harness.exe"));
            blind.pluginAck(items.isEmpty()
                                ? QString()
                                : items.at(0).toObject()
                                      .value(QStringLiteral("dispatch_id"))
                                      .toString(),
                            true, QString());
        }
        check("dsh model: 不完整的选择直接拒",
              !dd.dispatch(QStringLiteral("DeepSeek Harness.exe"), sid,
                           QString(), QStringLiteral("半截"), &why, nullptr,
                           QJsonObject{{QStringLiteral("providerId"),
                                        QStringLiteral("tr")}}) &&
                  why.contains(QStringLiteral("不完整")));
    }

    // 活体 harness（默认不跑）：AGENTRMC_DISPATCH_LIVE=<session id> 时真派一条
    // 探针进该会话并等回执，用来把路由问题和 UI 探针问题分开。
    const QByteArray live = qgetenv("AGENTRMC_DISPATCH_LIVE");
    if (!live.isEmpty()) {
        SessionDispatch sd;
        QObject::connect(&sd, &SessionDispatch::receipt,
                         [](const QString &id, const QString &exe,
                            const QString &sid, const QString &, const QString &) {
                             std::printf("LIVE RECEIPT %s %s %s\n",
                                         id.left(8).toUtf8().constData(),
                                         exe.toUtf8().constData(),
                                         sid.left(8).toUtf8().constData());
                             QCoreApplication::exit(0);
                         });
        QObject::connect(&sd, &SessionDispatch::failed,
                         [](const QString &, const QString &reason) {
                             std::printf("LIVE FAILED %s\n",
                                         reason.toUtf8().constData());
                             QCoreApplication::exit(2);
                         });
        QString reason;
        const QByteArray liveExe = qgetenv("AGENTRMC_DISPATCH_LIVE_EXE");
        const bool ok = sd.dispatch(
            liveExe.isEmpty() ? QStringLiteral("WorkBuddy.exe")
                              : QString::fromUtf8(liveExe),
            QString::fromUtf8(live), QString(),
            QStringLiteral("定向派发探针 LIVE-%1：只回复收到")
                .arg(QDateTime::currentMSecsSinceEpoch()),
            &reason);
        std::printf("live accepted=%d reason=%s\n", ok,
                    reason.toUtf8().constData());
        if (!ok) {
            return 2;
        }
        QTimer::singleShot(90000, [] {
            std::printf("LIVE TIMEOUT\n");
            QCoreApplication::exit(3);
        });
        return app.exec();
    }

    std::printf(failures == 0 ? "\nALL PASS\n" : "\n%d FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
