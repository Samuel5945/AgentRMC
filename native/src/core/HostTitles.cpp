#include "core/HostTitles.h"

#include <QFileInfo>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QUuid>

namespace {

// 宿主库是 WAL 的，应用开着时也在写：只读连接 + 唯一连接名，用完立刻摘掉。
//
// 标题的权威来源是宿主自己的 sessions 表，按优先级：
//   custom_title（用户在宿主里改过的名字） > title（宿主自动生成、会随对话更新的标题）。
// 只看 custom_title 不够：WorkBuddy 的 jsonl 里可以有多条 ai-title（AI 重新起名时
// 追加），派发页旧逻辑只取第一条 → 列表显示旧名，侧栏按新名点不到
// （2026-12-26 报「派发里 WorkBuddy AI 会话名称跟实际不一致导致无法派发」）。
QString queryTitles(const QString &home, const QString &sessionId,
                    QHash<QString, QString> *out) {
    const QString dbPath = home + QStringLiteral("/workbuddy.db");
    if (!QFileInfo::exists(dbPath)) {
        return QString();
    }
    const QString conn = QStringLiteral("armc_host_titles_") +
                         QUuid::createUuid().toString(QUuid::Id128);
    QString err;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        db.setDatabaseName(dbPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open()) {
            // 老库/测试库可能只有 custom_title 没有 title：按实际列拼查询，
            // 缺列就退到那一列，别让整个查询失败（宿主会话就全显示旧标题了）。
            bool hasTitle = false;
            bool hasCustom = false;
            QSqlQuery probe(db);
            if (probe.exec(QStringLiteral("PRAGMA table_info(sessions)"))) {
                while (probe.next()) {
                    const QString col = probe.value(1).toString();
                    if (col == QLatin1String("title")) {
                        hasTitle = true;
                    } else if (col == QLatin1String("custom_title")) {
                        hasCustom = true;
                    }
                }
            }
            probe.finish();
            QString expr;
            if (hasCustom && hasTitle) {
                expr = QStringLiteral(
                    "COALESCE(NULLIF(TRIM(custom_title), ''), "
                    "NULLIF(TRIM(title), ''))");
            } else if (hasCustom) {
                expr = QStringLiteral("NULLIF(TRIM(custom_title), '')");
            } else if (hasTitle) {
                expr = QStringLiteral("NULLIF(TRIM(title), '')");
            }
            if (!expr.isEmpty()) {
                QSqlQuery q(db);
                const QString sql =
                    QStringLiteral("SELECT id, ") + expr +
                    QStringLiteral(" FROM sessions") +
                    (sessionId.isEmpty() ? QString()
                                         : QStringLiteral(" WHERE id = ?"));
                q.prepare(sql);
                if (!sessionId.isEmpty()) {
                    q.addBindValue(sessionId);
                }
                if (q.exec()) {
                    while (q.next()) {
                        const QString id = q.value(0).toString();
                        const QString title = q.value(1).toString().trimmed();
                        if (id.isEmpty() || title.isEmpty()) {
                            continue;
                        }
                        if (out != nullptr) {
                            out->insert(id, title);
                        } else if (id == sessionId) {
                            err = title;  // 单查时用返回值带出去
                        }
                    }
                }
                q.finish();
            }
            db.close();
        }
        db = QSqlDatabase();
    }
    QSqlDatabase::removeDatabase(conn);
    return err;
}

}  // namespace

namespace HostTitles {

QString current(const QString &home, const QString &sessionId) {
    if (home.isEmpty() || sessionId.isEmpty()) {
        return QString();
    }
    return queryTitles(home, sessionId, nullptr);
}

QHash<QString, QString> titles(const QString &home) {
    QHash<QString, QString> out;
    if (home.isEmpty()) {
        return out;
    }
    queryTitles(home, QString(), &out);
    return out;
}

}  // namespace HostTitles
