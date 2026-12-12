#pragma once

#include <QHash>
#include <QString>

// 宿主侧的会话「当前标题」。
//
// WorkBuddy 把用户的重命名写在 <home>/workbuddy.db 的 sessions.custom_title 里，
// 而 jsonl 里的 aiTitle 不会跟着改。于是：
//   · 派发按旧标题去侧栏点行 → 「侧栏找不到会话行」（2026-12-01 用户截图）；
//   · 会话列表还显示旧名字，和宿主里看到的对不上。
// 这里只返回「被重命名过」的那部分（custom_title 非空）：没重命名就返回空，
// 调用方保持原有取值逻辑，不会被宿主自动标题覆盖。
namespace HostTitles {

QString current(const QString &home, const QString &sessionId);

// 一次读全表：派发列表逐行查会开 N 次库。
QHash<QString, QString> renames(const QString &home);

}  // namespace HostTitles
