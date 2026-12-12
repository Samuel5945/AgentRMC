#include "core/HostTitles.h"

#include <QFileInfo>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QUuid>

namespace {

// 宿主库是 WAL 的，应用开着时也在写：只读连接 + 唯一连接名，用完立刻摘掉。
QString queryRenames(const QString &home, const QString &sessionId,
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
            QSqlQuery q(db);
            if (sessionId.isEmpty()) {
                q.prepare(QStringLiteral(
                    "SELECT id, custom_title FROM sessions "
                    "WHERE custom_title IS NOT NULL AND custom_title != ''"));
            } else {
                q.prepare(QStringLiteral(
                    "SELECT id, custom_title FROM sessions "
                    "WHERE id = ? AND custom_title IS NOT NULL "
                    "AND custom_title != ''"));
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
                    } else {
                        err = title;  // 单查时用返回值带出去
                    }
                }
            }
            q.finish();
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
    return queryRenames(home, sessionId, nullptr);
}

QHash<QString, QString> renames(const QString &home) {
    QHash<QString, QString> out;
    if (home.isEmpty()) {
        return out;
    }
    queryRenames(home, QString(), &out);
    return out;
}

}  // namespace HostTitles
