// 正文产物路径识别的离线单测（core/FileRefs）。
//
// 这条链路反复出过事，每次都靠人肉看手机页面才发现：
//   2026-11-19  卡片名丢扩展名（「凝蓝_OS8」而不是「凝蓝_OS8.hwt」）
//   2026-11-20  项目外绝对路径整条丢失（abs 参数被白名单丢掉）
//   2026-11-25  Qoder 会话里一条「下载到手机」都不出现
//               —— 宿主的产物链接是 file:///D:/… 形式，而正则只认裸路径
//   2026-12-12  WorkBuddy AI 的图标包取不到 —— 交付物是没有后缀的 zip，
//               白名单只看扩展名，页面还误报成「已移动或删除」
// 所以这里按「写法矩阵」锁死：换一种来源/写法都加一条，而不是只补眼前那一例。
#include "core/FileRefs.h"

#include <QFile>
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

    // ---- 无扩展名文件：按文件头认类型（2026-12-12 WorkBuddy AI 图标包）----
    // 这一段要真文件：只读文件头前 12 字节，不靠名字猜。
    {
        QTemporaryDir temp;
        check("sniff: temp dir", temp.isValid());
        if (temp.isValid()) {
            const auto put = [&](const char *name, const QByteArray &bytes) {
                const QString path = temp.filePath(QString::fromUtf8(name));
                QFile f(path);
                f.open(QIODevice::WriteOnly);
                f.write(bytes);
                return path;
            };
            const auto sniff = [&](const char *name, const char *hex) -> QString {
                return FileRefs::sniffedExt(put(name, QByteArray::fromHex(hex)));
            };
            const auto is = [&](const char *name, bool got) {
                check(name, got);
            };

            // 用户实测的那一个：无后缀、内容是 zip。
            const QString pack =
                put("icons-OS11边缘折射", QByteArray::fromHex("504b0304140000000800"));
            is("sniff: extension-less zip", FileRefs::sniffedExt(pack) == QStringLiteral("zip"));
            is("shareableFile: extension-less zip", FileRefs::shareableFile(pack));
            check("downloadName: sniffed ext appended",
                  FileRefs::downloadName(pack) ==
                      QString::fromUtf8("icons-OS11边缘折射.zip"));

            // 认得出的格式矩阵：每一种都是「无后缀 + 对应文件头」。
            is("sniff: empty zip", sniff("a", "504b0506") == QStringLiteral("zip"));
            is("sniff: spanned zip", sniff("a", "504b0708") == QStringLiteral("zip"));
            is("sniff: png", sniff("a", "89504e470d0a1a0a") == QStringLiteral("png"));
            is("sniff: jpg", sniff("a", "ffd8ffe000104a464946") == QStringLiteral("jpg"));
            is("sniff: gif87a", sniff("a", "4749463761") == QStringLiteral("gif"));
            is("sniff: gif89a", sniff("a", "474946383961") == QStringLiteral("gif"));
            is("sniff: webp",
               sniff("a", "524946460c00000057454250") == QStringLiteral("webp"));
            is("sniff: wav",
               sniff("a", "524946460c00000057415645") == QStringLiteral("wav"));
            is("sniff: pdf", sniff("a", "255044462d312e37") == QStringLiteral("pdf"));
            is("sniff: mp4 (isom)",
               sniff("a", "000000186674797069736f6d") == QStringLiteral("mp4"));
            is("sniff: m4a (M4A brand)",
               sniff("a", "00000020667479704d344120") == QStringLiteral("m4a"));
            is("sniff: mov (qt brand)",
               sniff("a", "000000206674797071742020") == QStringLiteral("mov"));
            is("sniff: mp3 (ID3)", sniff("a", "494433030000") == QStringLiteral("mp3"));
            is("sniff: mp3 (frame sync)", sniff("a", "fffb9064") == QStringLiteral("mp3"));
            is("sniff: ico", sniff("a", "000001000100") == QStringLiteral("ico"));
            is("sniff: 7z", sniff("a", "377abcaf271c") == QStringLiteral("7z"));
            is("sniff: rar", sniff("a", "526172211a070100") == QStringLiteral("rar"));

            // 认不出的一律空：这是白名单的安全边界，不是「尽量放行」。
            // 文本（私钥/配置/源码）、未知二进制、空文件、RIFF 里不是 webp/wav
            // 的（avi）、ADTS AAC（不是 mp3）、弱魔数（BM/MZ）都不许冒充产物。
            is("sniff: text refused", sniff("id_rsa", "2d2d2d2d2d424547494e").isEmpty());
            is("sniff: unknown binary refused", sniff("a", "00010203040506070809").isEmpty());
            is("sniff: empty file refused", sniff("a", "").isEmpty());
            is("sniff: riff avi refused",
               sniff("a", "524946460c00000041564920").isEmpty());
            is("sniff: adts aac not mp3", sniff("a", "fff158c0").isEmpty());
            is("sniff: bmp magic too weak", sniff("a", "424d3a00000000000000").isEmpty());
            is("sniff: exe magic too weak", sniff("a", "4d5a9000030000000400").isEmpty());
            is("sniff: missing file refused",
               FileRefs::sniffedExt(temp.filePath(QStringLiteral("nope"))) == QString());

            // 名字已经说话了就不看内容：有扩展名的文件塞什么字节都按名字判。
            is("sniff: named file never sniffed (py)",
               sniff("tool.py", "504b0304140000000800").isEmpty());
            is("shareableFile: py with zip bytes still refused",
               !FileRefs::shareableFile(put("tool2.py", QByteArray::fromHex("504b0304"))));
            is("shareableFile: whitelisted ext wins by name",
               FileRefs::shareableFile(put("named.png", QByteArray::fromHex("504b0304"))));
            is("sniff: version-suffix name not sniffed",
               sniff("pack.v2", "504b0304140000000800").isEmpty());
            // 点文件是配置，不走文件头识别。
            is("sniff: dotfile never sniffed",
               sniff(".env", "504b0304140000000800").isEmpty());
            is("shareableFile: dotfile with zip bytes refused",
               !FileRefs::shareableFile(put(".gitignore", QByteArray::fromHex("504b0304"))));

            // downloadName：认不出 / 有扩展名 / 点文件的，名字原样不动。
            const QString notes = put("notes", QByteArray::fromHex("2d2d2d2d2d424547494e"));
            check("downloadName: unrecognized keeps bare name",
                  FileRefs::downloadName(notes) == QStringLiteral("notes"));
            const QString named = put("named.png", QByteArray::fromHex("89504e470d0a1a0a"));
            check("downloadName: named file keeps its name",
                  FileRefs::downloadName(named) == QStringLiteral("named.png"));
        }
    }

    // ---- hasExt：带点就算「自带类型」 ----
    {
        check("hasExt: bare name", !FileRefs::hasExt(QStringLiteral("icons-OS11边缘折射")));
        check("hasExt: named", FileRefs::hasExt(QStringLiteral("a.png")));
        check("hasExt: dotfile", FileRefs::hasExt(QStringLiteral(".env")));
    }

    std::printf(failures == 0 ? "\nALL PASS\n" : "\n%d FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
