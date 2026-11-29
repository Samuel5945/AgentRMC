#pragma once

#include <QString>
#include <QStringList>

// 正文里的产物路径识别（「产物面板」与「下载到手机」共用同一套口径）。
//
// 之所以单独成模块：这条链路反复出过事（2026-11-19 卡片名丢扩展名、2026-11-20
// 项目外绝对路径整条丢失、2026-11-25 Qoder 会话一条文件都显示不出来），每次都
// 靠人肉看手机页面才发现。抽出来之后可以用离线单测把写法矩阵锁死。
namespace FileRefs {

// 手机能下载的产物扩展名白名单。工作区里有 .env / 私钥 / 源码，不能因为
// 「能给 agent 写文件」就把整个目录放开。只放产物类：媒体、文档、压缩包、安装包。
// HarmonyOS 的 hwt/hap/hsp 都是 zip 壳的产物，跟 apk 同级。
bool shareableExt(const QString &path);

// 正文里的产物链接有两种写法，都要认：
//   ① 裸绝对路径        D:/ld-bili/out/x.mp4
//   ② file:/// URI      file:///D:/ld-bili/out/x.mp4
//      （Markdown `[成片](file:///D:/…/x.mp4)`、图片 `![封面](file:///…)`）
// Qoder / WorkBuddy 的回复几乎全是 ②（本机实测：Qoder 国际版 1005 处、Qoder CN
// 1289 处、WorkBuddy 885 处）。而按「盘符前紧挨边界字符」写的正则认不出 ②：
// `file:///` 里盘符前面是 `/`，不在边界集合里，于是整条都提不出来。
// URI 里的中文还可能是 percent 编码（%E5%BF%AB…），必须先解码再当路径用。
QString decodeFileUriPath(const QString &text);

// 正文里提到的**项目外绝对路径**（agent 常把产物写到桌面/别处）。盘符开头、
// 白名单扩展名；中文句读与闭括号不当路径字符，避免把
// 「封面（1920×1080，可上传）](C:/…/x.jpg」整句吞进路径里。
// 结果按出现顺序去重，路径一律用 '/' 分隔。
QStringList mentionedAbsPaths(const QString &text);

}  // namespace FileRefs
