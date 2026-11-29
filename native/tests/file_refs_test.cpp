// 正文产物路径识别的离线单测（core/FileRefs）。
//
// 这条链路反复出过事，每次都靠人肉看手机页面才发现：
//   2026-11-19  卡片名丢扩展名（「凝蓝_OS8」而不是「凝蓝_OS8.hwt」）
//   2026-11-20  项目外绝对路径整条丢失（abs 参数被白名单丢掉）
//   2026-11-25  Qoder 会话里一条「下载到手机」都不出现
//               —— 宿主的产物链接是 file:///D:/… 形式，而正则只认裸路径
// 所以这里按「写法矩阵」锁死：换一种来源/写法都加一条，而不是只补眼前那一例。
#include "core/FileRefs.h"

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

bool listIs(const QStringList &got, const QStringList &want) {
    return got == want;
}

QString dump(const QStringList &l) {
    return QStringLiteral("[") + l.join(QStringLiteral(", ")) + QStringLiteral("]");
}

void checkList(const char *name, const QStringList &got, const QStringList &want) {
    if (listIs(got, want)) {
        std::printf("PASS %s\n", name);
    } else {
        std::printf("FAIL %s\n  got:  %s\n  want: %s\n", name,
                    dump(got).toUtf8().constData(),
                    dump(want).toUtf8().constData());
        ++failures;
    }
}

}  // namespace

int main() {
    // ---- 扩展名白名单 ----
    check("shareableExt: hwt", FileRefs::shareableExt(QStringLiteral("凝蓝_OS8.hwt")));
    check("shareableExt: mp4", FileRefs::shareableExt(QStringLiteral("a/b/c.mp4")));
    check("shareableExt: uppercase", FileRefs::shareableExt(QStringLiteral("X.PNG")));
    check("shareableExt: rejects source", !FileRefs::shareableExt(QStringLiteral("main.cpp")));
    check("shareableExt: rejects env", !FileRefs::shareableExt(QStringLiteral(".env")));
    check("shareableExt: rejects no ext", !FileRefs::shareableExt(QStringLiteral("Makefile")));

    // ---- file:/// URI：Qoder / WorkBuddy 的主写法（2026-11-25 的真凶）----
    {
        // Markdown 链接：这是 Qoder 回复里最常见的形态。
        const QString md = QString::fromUtf8(
            "已产出：\n- [75 秒成片 · 4500 帧](file:///D:/ld-bili-v150/out/"
            "LiquidDesk-1.5.0-75s-4K60-r03.mp4)\n");
        checkList("file uri in markdown link",
                  FileRefs::mentionedAbsPaths(md),
                  {QStringLiteral("D:/ld-bili-v150/out/LiquidDesk-1.5.0-75s-4K60-r03.mp4")});
    }
    {
        // 图片语法：`![封面](file:///…)`，圆括号要紧跟路径尾部，不能被吞进来。
        const QString img = QString::fromUtf8(
            "![16:9 新版封面](file:///D:/ld-bili-v150/out/covers/cover_r02.jpg)");
        checkList("file uri in image syntax",
                  FileRefs::mentionedAbsPaths(img),
                  {QStringLiteral("D:/ld-bili-v150/out/covers/cover_r02.jpg")});
    }
    {
        // URI 里的中文是 percent 编码：不解码就找不到磁盘上的文件。
        const QString enc = QString::fromUtf8(
            "封面：[快休](file:///C:/Users/PC/Desktop/%E5%BF%AB%E4%BC%91"
            "B%E7%AB%99%E5%B0%81%E9%9D%A2-1920x1080.jpg)");
        checkList("file uri percent-decoded",
                  FileRefs::mentionedAbsPaths(enc),
                  {QString::fromUtf8("C:/Users/PC/Desktop/快休B站封面-1920x1080.jpg")});
    }
    {
        // 同一段里两条链接：都要提出来，且不能互相牵连（按位置拼而不是整串替换）。
        // 注意扩展名取白名单内的：.json 不在下载白名单里（那是刻意的安全边界），
        // 这里验的是「两条都认出来」，不是放宽白名单。
        const QString two = QString::fromUtf8(
            "- [校验单](file:///D:/w/out/verification-r03.txt)\n"
            "- [关键帧](file:///D:/w/out/contact-sheet.png)\n");
        checkList("two file uris in one message",
                  FileRefs::mentionedAbsPaths(two),
                  {QStringLiteral("D:/w/out/verification-r03.txt"),
                   QStringLiteral("D:/w/out/contact-sheet.png")});
    }
    {
        // .docx 不能被 .doc 抢先匹配掉（扩展名必须按长度倒序进正则）。
        checkList("longer extension wins",
                  FileRefs::mentionedAbsPaths(QStringLiteral("见 D:/w/报告.docx 这份")),
                  {QStringLiteral("D:/w/报告.docx")});
    }

    // ---- 裸绝对路径：老写法不能因为新写法而退化 ----
    {
        const QString plain = QString::fromUtf8(
            "产物在 D:/githubrepos/Windowsicon/dist/LiquidDesk-1.5.0-Setup.exe 里。");
        checkList("plain absolute path",
                  FileRefs::mentionedAbsPaths(plain),
                  {QStringLiteral("D:/githubrepos/Windowsicon/dist/LiquidDesk-1.5.0-Setup.exe")});
    }
    {
        // 反斜杠路径（Windows 风格正文）要归一到 '/'。
        const QString win = QString::fromUtf8(
            "看 `D:\\ld-bili-v150\\out\\LiquidDesk-75s.mp4` 这条");
        checkList("backslash path normalized",
                  FileRefs::mentionedAbsPaths(win),
                  {QStringLiteral("D:/ld-bili-v150/out/LiquidDesk-75s.mp4")});
    }

    // ---- 中文句读 / 闭括号不能当路径字符 ----
    {
        // 2026-11-20 实锤：整句中文被当成路径（rel=卡片层级已经拆好了…截图.png）。
        const QString sentence = QString::fromUtf8(
            "卡片层级已经拆好了，截图在 C:/Users/PC/Desktop/shot.png，看下。");
        checkList("chinese punctuation ends path",
                  FileRefs::mentionedAbsPaths(sentence),
                  {QStringLiteral("C:/Users/PC/Desktop/shot.png")});
    }
    {
        // 路径后面的闭括号不属于路径（Markdown `](C:/…/x.jpg)` 的尾巴）。
        const QString paren = QString::fromUtf8(
            "封面（1920×1080，可上传）](C:/Users/PC/Desktop/cover.jpg)");
        checkList("trailing paren stripped",
                  FileRefs::mentionedAbsPaths(paren),
                  {QStringLiteral("C:/Users/PC/Desktop/cover.jpg")});
    }

    // ---- 非白名单扩展名 / 无扩展名：一条都不该冒出来 ----
    {
        checkList("non-shareable ext ignored",
                  FileRefs::mentionedAbsPaths(QString::fromUtf8(
                      "改的是 D:/repo/native/src/main.cpp 和 D:/repo/.env")),
                  {});
    }

    // ---- 去重：同一路径出现两次只留一条 ----
    {
        const QString dup = QString::fromUtf8(
            "[封面](file:///D:/w/out/cover.jpg) 和 D:/w/out/cover.jpg 是同一张");
        checkList("duplicate path collapsed",
                  FileRefs::mentionedAbsPaths(dup),
                  {QStringLiteral("D:/w/out/cover.jpg")});
    }

    // ---- 解码函数本身：UNC / 非盘符 URI 不该被当成路径 ----
    {
        const QString unc = QString::fromUtf8(
            "见 file://server/share/a.png 这个（UNC 不支持）");
        checkList("unc file uri not treated as local path",
                  FileRefs::mentionedAbsPaths(unc), {});
    }

    std::printf(failures == 0 ? "\nALL PASS\n" : "\n%d FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
