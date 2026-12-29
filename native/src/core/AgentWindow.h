#pragma once

#include <QString>
#include <QStringList>

// 宿主 Agent 主窗口的探测与前置（Win32）。
// AgentRMC 不绑定具体宿主：hook 发通知时带 raise（进程映像名），这里按名字找窗口。
// 桌宠要判断「宿主 Agent 在不在」也走这里——枚举窗口比等 hook 心跳快且不依赖宿主配合。
namespace AgentWindow {

// 常见宿主的进程映像名，按优先级排；detectAgentExe 逐个试。
QStringList knownExes();

// 进程映像名 → 产品显示名（WorkBuddyAI.exe → WorkBuddy AI）。
// 未知名字去掉 .exe 原样返回，给菜单/气泡用，避免把裸 exe 名甩给用户。
QString displayName(const QString &exe);

// 反查：agent 显示名（桥 hook 的 title，如「ZCode」）→ 白名单 exe。有些宿主的
// hook 不带 raise（ZCode 的 stop hook 就没带），待办卡 agent_exe 为空会让外壳
// 的派发行（supported.includes(agent_exe)）永远不亮，落卡前用它补上。
QString exeForDisplayName(const QString &name);

// 找到就返回该进程映像名，都不在返回空串。preferred 非空时优先试它。
QString detectAgentExe(const QString &preferred = QString());

// 该映像名对应的宿主是否真活着（严格按这一个名字找窗口，不回落其它宿主）。
bool alive(const QString &exe);

// 该映像名的进程是否在跑（不看窗口）。托盘 / 隐藏窗口的宿主进程活着但没有
// 可交互窗口——alive() 会判否，这里判是。状态展示、Worker 表、「交给」下拉
// 用它；语音分流和 raise 仍必须 alive()（没窗口的话注入会打进别的窗口）。
bool processAlive(const QString &exe);

// 进程映像名是否属于该宿主（只认同一条产品线）。新版 WorkBuddy 5.13.4 的
// Electron 主进程改叫 WorkBuddyAI-app.exe / WorkBuddy-app.exe（启动器仍叫
// 老名字），按映像名找窗口/查进程时要认这一个别名。
bool imageMatchesHost(const QString &imageName, const QString &hostExe);

// 该映像名正在运行的进程的完整路径（第一个命中，取不到返回空）。宿主的安装
// 位置只在进程快照里拿得到——进程名本身不说明它装在哪个盘。
QString imagePath(const QString &exe);

// 前台窗口的进程映像名（取不到返回空）。
QString foregroundExe();

// 前台窗口若是已知宿主，返回它的映像名；否则空。
// 桌宠靠它判断「用户此刻在哪个 Agent 里说话」——比按候选顺序猜准得多。
QString foregroundAgentExe();

// 宿主是否在线（有可见主窗口）。等价于 detectAgentExe(preferred) 非空。
bool present(const QString &preferred = QString());

// 把该进程的主窗口拉到前台（最小化先还原，ALT 按放一下绕 SetForegroundWindow 限制）。
// exeName 为空时退回 ZCode.exe，兼容老手写 hook。找不到窗口就静默返回。
void raise(const QString &exeName);

// 不限「窗口是否可见」地找主窗口：宿主被收进托盘时 IsWindowVisible 为假，
// 但它仍是 EnumWindows 列表里的顶层窗口（标题通常还在）。取面积最大的那个；
// 隐藏窗口 rect 可能是 0，此时退回第一个匹配到的。找不到返回 nullptr。
void *mainWindowAny(const QString &exe);

// 按「窗口标题 == 产品显示名」找主窗，给映像名对不上的情况兜底：
// WorkBuddy.exe / WorkBuddyAI.exe 是同一产品的两个映像名，会话记录里的
// agentExe 未必等于当前进程的映像名；对不上时按 exe 永远找不到窗口，
// 遥控派发就会误报「宿主窗口被隐藏」（2026-11-19 手机端撞到）。
// 只认 Chromium 的窗口类（Chrome_WidgetWin_*），避免误命中浏览器标签页。
void *mainWindowByTitle(const QString &title);

// 诊断串（给报错用）：「N 扇窗口、M 扇可见、K 扇有标题」或「没启动」。
// 目的是让「进程没开 / 窗口被隐藏 / 映像名对不上」在错误信息里就能分开。
QString diagnose(const QString &exe);

// 该 exe 的进程是否在跑（不看窗口）。桥派发型宿主（OpenSquilla）的网关是它自己
// 的子服务，进程不在就没有网关，桥只会回「网关没连上」——所以派发前要先看这个。
bool processRunning(const QString &exe);

// 唤醒宿主主窗口：隐藏的 SW_SHOW 出来、最小化的 SW_RESTORE 还原，再抢前台。
// 返回是否真的找到并显示了一个窗口——派发侧靠它决定「重试」还是「报错」。
bool wake(const QString &exe);

// 派活时先把焦点落到聊天输入框的组合键（如 "ctrl+n"）。拉到前台≠焦点在输入框：
// Electron 宿主内部焦点可能停在编辑器/别的元素，直接 Ctrl+V 会粘错地方或丢弃。
// 返回空 = 该宿主没有已知聚焦键，调用方退回「等焦点稳定后直接粘贴」。
QString chatFocusCombo(const QString &exe);

// 该宿主当前「面积最大」的可见标题窗口，返回值实为 HWND（头文件不引
// windows.h，所以用 void*）。按面积挑而不靠枚举顺序：WorkBuddy 收起时只是
// 个 314×50 的悬浮挂件，z 序第一扇窗不等于主面页。找不到返回 nullptr。
void *mainWindow(const QString &exe);

}  // namespace AgentWindow
