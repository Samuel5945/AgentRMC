#pragma once

#include <QHash>
#include <QString>

// 宿主侧的会话「当前标题」。
//
// 权威来源是 <home>/workbuddy.db 的 sessions 表：
//   · custom_title：用户在宿主里改过名（优先）；
//   · title：宿主自动生成的标题，会话进行中会再生成（jsonl 的 aiTitle 可有多条，
//     只有第一条不代表当前名字）。
// 派发按标题在侧栏点行、会话列表与聊天页也显示它；只认其中一边都会跟宿主对不上。
// 两列都空/老库缺列时返回空，调用方保持原有 jsonl 取值逻辑。
namespace HostTitles {

QString current(const QString &home, const QString &sessionId);

// 一次读全表：派发列表逐行查会开 N 次库。
QHash<QString, QString> titles(const QString &home);

}  // namespace HostTitles
