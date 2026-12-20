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

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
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

    // ---- 统一提取器 mentionedPaths（2026-12-19：DSH 的附件取不到）----
    // 以下前三条都是本机真实会话里抓到的原文，不是编的夹具。
    {
        // DSH：目录名带全角括号，宿主按 CommonMark 把链接目标用尖括号包住。
        // 以前页面正则不认「<」当边界，又把全角「（」当边界、「）」当路径字符，
        // 于是每条都从括号中间切开：rel=时钟居中）/孤峰3D/… → 404 →「取不到」。
        const QString base = QString::fromUtf8("D:/githubrepos/一镜到底主题构建器/产物/孤峰系列（时钟居中）/孤峰3D/宣传片/双版制作脚本/");
        const QString dsh = QString::fromUtf8(
            "![横屏B站版预览接触表](<D:/githubrepos/一镜到底主题构建器/产物/"
            "孤峰系列（时钟居中）/孤峰3D/宣传片/双版制作脚本/预览/横屏B站版_预览接触表.jpg>)\n\n"
            "动态样片：[横屏录屏段](<D:/githubrepos/一镜到底主题构建器/产物/"
            "孤峰系列（时钟居中）/孤峰3D/宣传片/双版制作脚本/预览/录屏段_横屏_1080p.mp4>) · "
            "[竖屏录屏段](<D:/githubrepos/一镜到底主题构建器/产物/"
            "孤峰系列（时钟居中）/孤峰3D/宣传片/双版制作脚本/预览/录屏段_竖屏_1080p.mp4>)");
        checkList("dsh: angle-wrapped links with full-width parens",
                  FileRefs::mentionedPaths(dsh),
                  {base + QString::fromUtf8("预览/横屏B站版_预览接触表.jpg"),
                   base + QString::fromUtf8("预览/录屏段_横屏_1080p.mp4"),
                   base + QString::fromUtf8("预览/录屏段_竖屏_1080p.mp4")});
    }
    {
        // 从括号中间切出来的半截，一条都不许冒出来（不带 baseDir 时相对路径不出）。
        const QString cut = QString::fromUtf8("（时钟居中）/孤峰3D/预览/a.mp4，");
        checkList("half path cut from inside full-width paren rejected (no base)",
                  FileRefs::mentionedPaths(cut), {});
        // 相对路径从最左边的边界起跳：前面的文字会留在第一段里（「说（时钟居中）」），
        // 不会从括号中间切出「时钟居中）/…」。这种带正文的结果在磁盘上不存在，
        // 服务端按文件存在性过滤掉——提取器不替磁盘下结论。
        checkList("relative path starts at leftmost boundary (prose stays in first segment)",
                  FileRefs::mentionedPaths(QString::fromUtf8("说（时钟居中）/孤峰3D/预览/a.mp4，"),
                                           QStringLiteral("D:/w")),
                  {QString::fromUtf8("D:/w/说（时钟居中）/孤峰3D/预览/a.mp4")});
        // 带上 baseDir 后，全角括号目录的绝对路径仍然只出完整的一条：绝对路径
        // 认过就抹掉，相对路径规则不会在它的尾巴上再切一次。
        const QString whole = QString::fromUtf8(
            "成片：D:/out/孤峰系列（时钟居中）/孤峰3D/预览/a.mp4，请看。");
        checkList("abs path with parens is not re-cut when baseDir is set",
                  FileRefs::mentionedPaths(whole, QStringLiteral("D:/out")),
                  {QString::fromUtf8("D:/out/孤峰系列（时钟居中）/孤峰3D/预览/a.mp4")});
        // 绝对路径前面没有边界字符（认不出来）时，也不能从括号中间切出半截。
        const QString noBoundary = QString::fromUtf8("|D:/out/孤峰系列（时钟居中）/孤峰3D/预览/a.mp4，");
        checkList("no half path even when the absolute path has no boundary before it",
                  FileRefs::mentionedPaths(noBoundary, QStringLiteral("D:/out")), {});
    }
    {
        // Qoder：file:/// URI，链接后面紧跟全角括号的说明。
        const QString q = QString::fromUtf8(
            "- **白昼 3D**：[孤峰3D_OS11.hwt](file:///D:/githubrepos/一镜到底主题构建器/产物/"
            "孤峰系列（时钟居中）/孤峰3D/孤峰3D_OS11.hwt)（之前已验收）\n"
            "- **夜晚 3D**：[孤峰3D夜晚_OS11.hwt](file:///D:/githubrepos/一镜到底主题构建器/产物/"
            "孤峰系列（时钟居中）/孤峰3D/孤峰3D夜晚_OS11.hwt)（本次新生成，标题“孤峰 夜晚 (3D)”）");
        checkList("qoder: file uri followed by full-width paren note",
                  FileRefs::mentionedPaths(q),
                  {QString::fromUtf8("D:/githubrepos/一镜到底主题构建器/产物/孤峰系列（时钟居中）/孤峰3D/孤峰3D_OS11.hwt"),
                   QString::fromUtf8("D:/githubrepos/一镜到底主题构建器/产物/孤峰系列（时钟居中）/孤峰3D/孤峰3D夜晚_OS11.hwt")});
    }
    {
        // DSH 的 present 工具参数 / 命令行里的工作区相对路径：用会话工作目录补成绝对。
        const QString rel = QString::fromUtf8(
            "python builder/tools/os11_to_spatial.py \"产物/孤峰系列（时钟居中）/孤峰3D/孤峰3D_OS11.hwt\" --verify");
        checkList("relative path resolved against baseDir",
                  FileRefs::mentionedPaths(rel, "D:\\githubrepos\\一镜到底主题构建器"),
                  {QString::fromUtf8("D:/githubrepos/一镜到底主题构建器/产物/孤峰系列（时钟居中）/孤峰3D/孤峰3D_OS11.hwt")});
        checkList("relative path ignored without baseDir",
                  FileRefs::mentionedPaths(rel), {});
    }
    {
        // Markdown 圆括号写法的相对路径、以及第一个目录段本身就带括号的相对路径。
        const QString md = QString::fromUtf8("- [成片](产物/成片/横屏.mp4)\n- [对照](孤峰系列（时钟居中）/对照.jpg)");
        checkList("relative path in plain markdown link",
                  FileRefs::mentionedPaths(md, QStringLiteral("D:/w")),
                  {QStringLiteral("D:/w/产物/成片/横屏.mp4"),
                   QString::fromUtf8("D:/w/孤峰系列（时钟居中）/对照.jpg")});
    }
    {
        // 裸绝对路径的目录名带全角括号：括号是路径的一部分，句读才是终点。
        const QString bare = QString::fromUtf8("成片在 D:/out/孤峰系列（时钟居中）/成片/孤峰3D.mp4，请查收。");
        checkList("bare absolute path keeps full-width parens",
                  FileRefs::mentionedPaths(bare),
                  {QString::fromUtf8("D:/out/孤峰系列（时钟居中）/成片/孤峰3D.mp4")});
    }
    {
        // 顺序按出现位置：present 清单之外正文里先提到的排前面。
        const QString mixed = QString::fromUtf8(
            "先看 C:/Users/PC/Desktop/cover.jpg，再看 [成片](<D:/out/成片（终版）.mp4>)。");
        checkList("hits ordered by position",
                  FileRefs::mentionedPaths(mixed),
                  {QStringLiteral("C:/Users/PC/Desktop/cover.jpg"),
                   QString::fromUtf8("D:/out/成片（终版）.mp4")});
    }
    {
        // 网址不是产物：一条都不该冒出来（相对路径规则不能从 URL 中段起跳）。
        const QString noise = QString::fromUtf8(
            "见 https://example.com/a/b.png 和 http://x.y/z.mp4?x=1");
        checkList("urls are not relative paths",
                  FileRefs::mentionedPaths(noise, QStringLiteral("D:/w")), {});
        // ./x/y.png 是合法的工作区相对路径（存不存在由服务端查磁盘决定）。
        checkList("dot-slash relative path resolves",
                  FileRefs::mentionedPaths(QString::fromUtf8("见 ./x/y.png"),
                                           QStringLiteral("D:/w")),
                  {QStringLiteral("D:/w/x/y.png")});
    }

    // ---- 声明的 Content-Type 要与扩展名自洽（2026-12-19：.hwt 被加 .txt）----
    {
        const auto type = [](const char *n) {
            return FileRefs::contentTypeFor(QString::fromUtf8(n));
        };
        // 系统表里没有的扩展名：不许声明通用类型，否则安卓下载器会改名。
        check("content-type: hwt is not generic",
              type("凝蓝_OS8.hwt") == QByteArrayLiteral("application/x-hwt"));
        check("content-type: hwt is not text/plain",
              type("a.hwt") != QByteArrayLiteral("text/plain") &&
                  type("a.hwt") != QByteArrayLiteral("application/octet-stream"));
        check("content-type: hap", type("a.HAP") == QByteArrayLiteral("application/x-hap"));
        check("content-type: hsp", type("a.hsp") == QByteArrayLiteral("application/x-hsp"));
        // 系统登记过的类型：用与安卓一致的名字，类型 ↔ 扩展名互相认得。
        check("content-type: png", type("a.png") == QByteArrayLiteral("image/png"));
        check("content-type: jpg", type("a.JPG") == QByteArrayLiteral("image/jpeg"));
        check("content-type: webp", type("a.webp") == QByteArrayLiteral("image/webp"));
        check("content-type: mp4", type("a.mp4") == QByteArrayLiteral("video/mp4"));
        check("content-type: txt", type("a.txt") == QByteArrayLiteral("text/plain"));
        check("content-type: zip", type("icons-OS11边缘折射.zip") == QByteArrayLiteral("application/zip"));
        check("content-type: apk",
              type("a.apk") == QByteArrayLiteral("application/vnd.android.package-archive"));
        // 无扩展名的名字：下载名会先补上文件头认出的扩展名，这里只是兜底。
        check("content-type: no ext falls back to octet-stream",
              type("noext") == QByteArrayLiteral("application/octet-stream"));
    }

    // ---- chatFiles：聊天页「下载到手机」清单由服务端解析并逐个到磁盘核实 ----
    // 这一段要真文件：清单只留磁盘上确实存在、类型可下的。
    {
        QTemporaryDir temp;
        check("chatFiles: temp dir", temp.isValid());
        if (temp.isValid()) {
            const QString root = temp.filePath(QString::fromUtf8("主题项目"));
            const QString sub =
                root + QString::fromUtf8("/产物/孤峰系列（时钟居中）/孤峰3D");
            check("chatFiles: mkpath", QDir().mkpath(sub));
            const auto put = [](const QString &path, const char *bytes) {
                QFile f(path);
                f.open(QIODevice::WriteOnly);
                f.write(bytes);
                return path;
            };
            const QString hwtRel =
                QString::fromUtf8("产物/孤峰系列（时钟居中）/孤峰3D/孤峰3D_OS11.hwt");
            const QString hwt = put(root + QLatin1Char('/') + hwtRel, "PK\003\004hwt");
            const QString mp4 =
                put(sub + QString::fromUtf8("/成片.mp4"), "xxxxxx");
            const QString cover = put(sub + QString::fromUtf8("/封面.jpg"), "xx");
            put(sub + QString::fromUtf8("/build.py"), "print(1)");
            const QString packRel = QString::fromUtf8("icons-OS11边缘折射");
            put(root + QLatin1Char('/') + packRel, "PK\003\004pack");

            // DSH 的真实形态：present 给的是工作区相对路径，正文里又是尖括号链接。
            // 同一文件只出一张；工作区内的给 rel；present 的排在正文提到的前面。
            const QString text = QString::fromUtf8("成片：[横屏](<") + mp4 +
                                 QString::fromUtf8(">)\n封面 ") + cover +
                                 QString::fromUtf8("\n脚本 ") + sub +
                                 QString::fromUtf8("/build.py\n没生成 ") + sub +
                                 QString::fromUtf8("/不存在的成片.mp4");
            const QJsonArray files = FileRefs::chatFiles(
                {hwtRel, packRel}, text, root, root);
            check("chatFiles: four downloadable files (py and missing excluded)",
                  files.size() == 4);
            const auto entry = [&files](int i, const QString &key) {
                return files.at(i).toObject().value(key).toString();
            };
            check("chatFiles: presented first (hwt rel)",
                  entry(0, QStringLiteral("rel")) == hwtRel &&
                      entry(0, QStringLiteral("name")) ==
                          QString::fromUtf8("孤峰3D_OS11.hwt"));
            check("chatFiles: extension-less pack kept bare (no rel rewrite)",
                  entry(1, QStringLiteral("rel")) == packRel &&
                      entry(1, QStringLiteral("name")) == packRel);
            check("chatFiles: angle-wrapped link resolved to rel",
                  entry(2, QStringLiteral("rel")) ==
                      QString::fromUtf8("产物/孤峰系列（时钟居中）/孤峰3D/成片.mp4"));
            check("chatFiles: bare path resolved to rel",
                  entry(3, QStringLiteral("rel")) ==
                      QString::fromUtf8("产物/孤峰系列（时钟居中）/孤峰3D/封面.jpg"));
            bool allRel = true;
            for (const QJsonValue &v : files) {
                const QJsonObject o = v.toObject();
                allRel = allRel && !o.value(QStringLiteral("rel")).toString().isEmpty() &&
                         o.value(QStringLiteral("abs")).toString().isEmpty() &&
                         o.value(QStringLiteral("size")).toDouble() > 0;
            }
            check("chatFiles: in-project entries are rel only and carry size", allRel);

            // 同一文件既在 present 里又在正文里：只出一张。
            const QJsonArray twice =
                FileRefs::chatFiles({hwtRel}, QString::fromUtf8("见 ") + hwt, root, root);
            check("chatFiles: same file via present and text collapses", twice.size() == 1);

            // scopeRoot 为空（待办卡没有项目）：不出 rel——rel 在服务端定位不到目录，
            // 是一条必 404 的链接。能走的只有 abs（文件在 AppData 等禁区里的，abs 也
            // 不出）。 TEMP 落在哪儿因机器而异，所以这里只断言「没有 rel」。
            {
                const QJsonArray noScope =
                    FileRefs::chatFiles({hwtRel}, QString(), root, QString());
                bool noRel = true;
                for (const QJsonValue &v : noScope) {
                    const QJsonObject o = v.toObject();
                    noRel = noRel && o.value(QStringLiteral("rel")).toString().isEmpty() &&
                            !o.value(QStringLiteral("abs")).toString().isEmpty();
                }
                check("chatFiles: no scopeRoot means no rel", noRel);
                // 同一批文件，给了 scopeRoot 就全走 rel（两条作用域不混出）。
                const QJsonArray scoped =
                    FileRefs::chatFiles({hwtRel}, QString(), root, root);
                check("chatFiles: scopeRoot turns the same file into rel",
                      scoped.size() == 1 &&
                          scoped.at(0).toObject().value(QStringLiteral("rel")).toString() ==
                              hwtRel &&
                          scoped.at(0).toObject().value(QStringLiteral("abs")).toString().isEmpty());
            }

            // 上限 8 条。
            check("chatFiles: mkpath out", QDir().mkpath(root + QStringLiteral("/out")));
            QStringList many;
            for (int i = 0; i < 12; ++i) {
                const QString rel = QStringLiteral("out/f%1.mp4").arg(i);
                put(root + QLatin1Char('/') + rel, "x");
                many.append(rel);
            }
            check("chatFiles: capped at 8",
                  FileRefs::chatFiles(many, QString(), root, root).size() == 8);
            check("chatFiles: hwt file really exists (sanity)",
                  QFileInfo(hwt).isFile());
        }
    }

    // ---- 项目外禁区（scope=abs 才查；工作区内的 rel 不受它影响）----
    {
        check("absPathAllowed: windows denied",
              !FileRefs::absPathAllowed(QStringLiteral("C:/Windows/System32/a.png")));
        check("absPathAllowed: program files denied",
              !FileRefs::absPathAllowed(QStringLiteral("C:/Program Files/x/a.png")));
        check("absPathAllowed: appdata denied",
              !FileRefs::absPathAllowed(
                  QStringLiteral("C:/Users/PC/AppData/Local/Temp/a.png")));
        check("absPathAllowed: normal dir allowed",
              FileRefs::absPathAllowed(QStringLiteral("D:/out/a.png")));
    }

    std::printf(failures == 0 ? "\nALL PASS\n" : "\n%d FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
