#pragma once

#include <QJsonArray>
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

// 文件名是不是已经「自带类型」：只要带点就算（.env / .gitignore 这类点文件也算）。
// 用来决定要不要看文件头——见下面 sniffedExt 的边界。
bool hasExt(const QString &fileName);

// 无扩展名文件按**文件头**认出的扩展名，认不出返回空。
//
// 起因（2026-12-12 用户实测「WorkBuddy AI 文件取不到」）：agent 交付的图标包
// 是 `icons-OS11边缘折射` 这种**没有后缀**的 zip（本机 WorkBuddy AI 库里 6 条
// present_files 产物全是这种）。只看扩展名的白名单把它判成「不许下」，页面又
// 只会报「可能已移动或删除」——文件明明就在磁盘上。
//
// 边界（与白名单是同一个安全口径，不是放宽）：
//   - 名字里带点的（有扩展名、或是点文件），一律**不看内容**：`x.py` 塞一个 zip
//     也还是不许下，`x.png` 也还是 png。文件头只在名字不说话时才发言。
//   - 只认魔数够长、不会误判的**二进制**产物格式（zip / 图片 / PDF / 音视频 /
//   7z / rar）。文本类一律不认：无后缀的文本里有私钥（id_rsa）、配置、源码。
//   - 文件不存在 / 打不开 / 空文件 → 空（视为认不出）。
QString sniffedExt(const QString &path);

// 磁盘上这个文件能不能下到手机：名字里有白名单扩展名，或者没有扩展名但文件头
// 认得出是产物。**只用于磁盘上确实存在的文件**；正文里提到、未必存在的路径仍
// 只用 shareableExt（不做磁盘探测）。
bool shareableFile(const QString &path);

// 下发时用的文件名（Content-Disposition 用）：无扩展名的补上文件头认出的那个，
// 否则手机上存下来的还是没后缀的文件、系统不知道拿什么打开。其余原样。
QString downloadName(const QString &path);

// 正文里的产物链接有两种写法，都要认：
//   ① 裸绝对路径        D:/ld-bili/out/x.mp4
//   ② file:/// URI      file:///D:/ld-bili/out/x.mp4
//      （Markdown `[成片](file:///D:/…/x.mp4)`、图片 `![封面](file:///…)`）
// Qoder / WorkBuddy 的回复几乎全是 ②（本机实测：Qoder 国际版 1005 处、Qoder CN
// 1289 处、WorkBuddy 885 处）。而按「盘符前紧挨边界字符」写的正则认不出 ②：
// `file:///` 里盘符前面是 `/`，不在边界集合里，于是整条都提不出来。
// URI 里的中文还可能是 percent 编码（%E5%BF%AB…），必须先解码再当路径用。
QString decodeFileUriPath(const QString &text);

// 正文里提到的产物路径——**唯一出口**（聊天页文件条与产物面板都走它）。
//
// 为什么要收成一个：以前页面 JS 一套正则（气泡）、这里一套（面板）、宿主的
// present 结果又各认各的，每个宿主写链接的习惯不同，换一种写法就砸中其中一个：
//   Qoder      [成片](file:///D:/…/x.mp4)
//   DSH        [成片](<D:/…/孤峰系列（时钟居中）/…/x.mp4>)   ← 路径带括号，
//              CommonMark 要求用尖括号包住；页面正则不认「<」，又把全角「（」
//              当边界、「）」当路径字符，于是从括号中间切出一条垃圾相对路径
//              （2026-12-19 LAN trace 实锤：rel=时钟居中）/孤峰3D/… → 404）
//   WorkBuddy  `产物/OS8成品/凝蓝_OS8.hwt`（工作区相对路径，正文里带反引号）
//
// 认的写法：裸绝对路径（正/反斜杠）、file:/// URI（percent 解码）、Markdown
// 链接目标（圆括号与尖括号两种包法）、工作区相对路径（用 baseDir 补成绝对；
// baseDir 为空时相对路径不出）。只收白名单扩展名。
// 结果一律绝对路径、'/' 分隔、按出现顺序去重。
QStringList mentionedPaths(const QString &text, const QString &baseDir = QString());

// mentionedPaths 的「只要绝对路径」形态：产物面板的「正文提到的项目外产物」用。
QStringList mentionedAbsPaths(const QString &text);

// 下发这个文件时声明的 Content-Type。
//
// 原则：**声明的类型要能在手机系统里反查回同一个扩展名**。安卓下载器的规则
// （AOSP DownloadProvider/Helpers.chooseExtensionFromFilename）：扩展名系统
// 不认识、或它登记的 MIME 与声明的类型不一致，就把扩展名整个换成「声明类型
// 对应的扩展名」；只有声明的类型查不到对应扩展名时才原样保留。Chrome 安卓端
// 还把 text/plain、application/octet-stream、空都当「通用类型」再去反查。
// 所以 .hwt 这类系统表里没有的扩展名不能声明 octet-stream（会被换成 .bin 或
// .txt，2026-12-19 用户实测），要声明一个查不到扩展名的 application/x-<ext>。
// 有系统登记的类型用与安卓 MimeUtils 一致的名字（jpg↔image/jpeg、
// apk↔application/vnd.android.package-archive…），桌面 Chromium 对「已有扩展名
// 的文件名」本来就不改（net::GenerateFileName）。
QByteArray contentTypeFor(const QString &path);

// 项目外绝对路径（scope=abs）的禁区：系统目录不许借手机下载。
bool absPathAllowed(const QString &abs);

// 一条 assistant 消息的「下载到手机」清单——聊天页唯一的数据来源。
//
// presented：宿主摆出来的产物（Qoder/WorkBuddy 的 present_files、DSH 的
// deliverables），顺序由 agent 定；text：正文（用 mentionedPaths 补提）。
// 逐个到磁盘上核实，只留真能下的：
//   - 不存在 / 在禁区里（见 absPathAllowed）/ 类型不许下（shareableFile）的不出，
//     不留「点了才知道取不到」的死卡片；
//   - root：解析相对路径用的工作目录（会话 cwd）；
//   - scopeRoot：/m/file?scope=project 会按它拼回去的目录。文件在它下面才给
//     {rel,name,size}，否则给 {abs,name,size}。scopeRoot 为空时一律 abs。
// 同一个文件只出一次；最多 8 条。
QJsonArray chatFiles(const QStringList &presented, const QString &text,
                     const QString &root, const QString &scopeRoot);

}  // namespace FileRefs
