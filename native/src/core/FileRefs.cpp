#include "core/FileRefs.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <QVector>

#include <algorithm>

namespace {

// 与 docs/download-contract.md 同一份口径：手机端只下这些产物类扩展名。
const QSet<QString> kShareableExt = {
    QStringLiteral("png"),  QStringLiteral("jpg"),  QStringLiteral("jpeg"),
    QStringLiteral("gif"),  QStringLiteral("webp"), QStringLiteral("bmp"),
    QStringLiteral("svg"),  QStringLiteral("ico"),  QStringLiteral("mp4"),
    QStringLiteral("mov"),  QStringLiteral("webm"), QStringLiteral("mkv"),
    QStringLiteral("mp3"),  QStringLiteral("wav"),  QStringLiteral("m4a"),
    QStringLiteral("pdf"),  QStringLiteral("md"),   QStringLiteral("txt"),
    QStringLiteral("doc"),  QStringLiteral("docx"), QStringLiteral("xls"),
    QStringLiteral("xlsx"), QStringLiteral("ppt"),  QStringLiteral("pptx"),
    QStringLiteral("zip"),  QStringLiteral("7z"),   QStringLiteral("rar"),
    QStringLiteral("exe"),  QStringLiteral("msi"),  QStringLiteral("apk"),
    QStringLiteral("hwt"),  QStringLiteral("hap"),  QStringLiteral("hsp")};

}  // namespace

namespace FileRefs {

bool shareableExt(const QString &path) {
    const QString ext = QFileInfo(path).suffix().toLower();
    return !ext.isEmpty() && kShareableExt.contains(ext);
}

bool hasExt(const QString &fileName) {
    // 点文件（.env）也算「自带类型」：它们几乎都是配置，不走文件头识别。
    return fileName.contains(QLatin1Char('.'));
}

namespace {

// head[offset:] 是否以 hex 签名开头。
bool hasSig(const QByteArray &head, int offset, const char *hex) {
    const QByteArray sig = QByteArray::fromHex(hex);
    return head.size() >= offset + sig.size() &&
           head.mid(offset, sig.size()) == sig;
}

// 文件头（前 12 字节）→ 扩展名。只收魔数够长、不会误判的二进制产物格式：
//   - zip 的三种开头都认（普通 `PK\x03\x04`、空包 `PK\x05\x06`、分卷 `PK\x07\x08`）；
//     apk / hwt / docx 这类 zip 壳的无后缀产物补 `.zip` 是对的，系统解得开。
//   - mp4 一族看 ftyp 的 major brand：`M4A ` 是纯音频、`qt  ` 是 mov，其余按 mp4。
//   - mp3 只认 ID3 与 MPEG Layer III 帧同步；ADTS AAC（layer 位为 00）不冒充 mp3。
//   - 故意不认：bmp / exe（`BM`、`MZ` 只有两个字节，太容易撞）、svg / md / txt
//     （文本）、doc / xls / ppt / msi（OLE2 复合文档，同一个魔数对应好几种类型）。
//     认不出就当「不许下」，宁缺勿滥。
QString sniffMagic(const QByteArray &head) {
    if (hasSig(head, 0, "504b0304") || hasSig(head, 0, "504b0506") ||
        hasSig(head, 0, "504b0708")) {
        return QStringLiteral("zip");
    }
    if (hasSig(head, 0, "89504e470d0a1a0a")) {
        return QStringLiteral("png");
    }
    if (hasSig(head, 0, "ffd8ff")) {
        return QStringLiteral("jpg");
    }
    if (hasSig(head, 0, "4749463761") || hasSig(head, 0, "474946383961")) {
        return QStringLiteral("gif");  // GIF87a / GIF89a
    }
    if (hasSig(head, 0, "52494646")) {  // RIFF
        if (hasSig(head, 8, "57454250")) {
            return QStringLiteral("webp");
        }
        if (hasSig(head, 8, "57415645")) {
            return QStringLiteral("wav");
        }
        return QString();  // RIFF 壳里还有 avi 等，认不出具体类型就放掉
    }
    if (hasSig(head, 0, "255044462d")) {
        return QStringLiteral("pdf");  // %PDF-
    }
    if (hasSig(head, 4, "66747970")) {  // ....ftyp
        const QByteArray brand = head.mid(8, 4);
        if (brand == QByteArrayLiteral("M4A ") || brand == QByteArrayLiteral("M4B ") ||
            brand == QByteArrayLiteral("M4P ")) {
            return QStringLiteral("m4a");
        }
        return brand == QByteArrayLiteral("qt  ") ? QStringLiteral("mov")
                                                  : QStringLiteral("mp4");
    }
    if (hasSig(head, 0, "494433")) {
        return QStringLiteral("mp3");  // ID3v2
    }
    // MPEG 音频帧同步：11 个 1 + 版本 2 位 + layer 2 位，这里只认 Layer III（01）。
    if (head.size() >= 2 && static_cast<unsigned char>(head.at(0)) == 0xFF &&
        (static_cast<unsigned char>(head.at(1)) & 0xE6) == 0xE2) {
        return QStringLiteral("mp3");
    }
    if (hasSig(head, 0, "00000100")) {
        return QStringLiteral("ico");
    }
    if (hasSig(head, 0, "377abcaf271c")) {
        return QStringLiteral("7z");
    }
    if (hasSig(head, 0, "526172211a07")) {
        return QStringLiteral("rar");  // RAR4 与 RAR5 的头都是 Rar!\x1a\x07
    }
    return QString();
}

}  // namespace

QString sniffedExt(const QString &path) {
    const QFileInfo fi(path);
    // 名字已经说话了就不看内容：扩展名不在白名单的文件，塞什么字节都不许下。
    if (hasExt(fi.fileName()) || !fi.isFile()) {
        return QString();
    }
    QFile f(fi.absoluteFilePath());
    if (!f.open(QIODevice::ReadOnly)) {
        return QString();
    }
    return sniffMagic(f.read(12));
}

bool shareableFile(const QString &path) {
    return shareableExt(path) || !sniffedExt(path).isEmpty();
}

QString downloadName(const QString &path) {
    const QString name = QFileInfo(path).fileName();
    const QString ext = sniffedExt(path);
    return ext.isEmpty() ? name : name + QLatin1Char('.') + ext;
}

QString decodeFileUriPath(const QString &text) {
    // 只处理 scheme 与紧跟着的路径：把 file:/// 前缀抹掉、顺手 percent 解码，
    // 剩下的就是普通路径，于是路径正则不需要为 URI 单独开一套规则。
    static const QRegularExpression fileUri(
        QStringLiteral("file:///([A-Za-z]:"
                       "[^\\s\"'<>|`\\r\\n，。；：、！？)\\]}】》]*)"));
    QString out;
    out.reserve(text.size());
    int last = 0;
    // 按位置拼，不做「整串替换」：同一段文本里出现两条同名链接时，
    // replace 会把后一条也一起改掉，位置信息就乱了。
    QRegularExpressionMatchIterator it = fileUri.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        out += text.mid(last, m.capturedStart(0) - last);
        // 解码失败（半截 %E5 之类）就退回原串：宁可用编码名去试，也别整条丢掉。
        const QString decoded =
            QUrl::fromPercentEncoding(m.captured(1).toUtf8());
        out += decoded.isEmpty() ? m.captured(1) : decoded;
        last = m.capturedEnd(0);
    }
    out += text.mid(last);
    // file://host/share/x 这种 UNC 写法不支持（手机端也下不了），但残留的
    // "file://" 会让裸路径正则误判成相对路径，一并抹掉。
    out.remove(QRegularExpression(QStringLiteral("file://")));
    return out;
}

namespace {

// 白名单扩展名拼进正则的片段：按长度倒序，否则 `doc` 排在 `docx` 前面时
// `a.docx` 会先匹配到 `doc`、再被 `(?![A-Za-z0-9])` 拒掉，整条就丢了。
const QString &shareableExtPattern() {
    static const QString extList = [] {
        QStringList exts(kShareableExt.values());
        std::sort(exts.begin(), exts.end(), [](const QString &a, const QString &b) {
            return a.size() != b.size() ? a.size() > b.size() : a < b;
        });
        return exts.join(QLatin1Char('|'));
    }();
    return extList;
}

// 路径字符的「硬终点」：空白、引号、尖括号、竖线、中文句读、各种闭括号。
// 全角「（」「）」**不是**终点——Windows 目录名里常见（「孤峰系列（时钟居中）」），
// 把它当边界就会从括号中间切出半截路径（2026-12-19 的真凶）。
const char *const kPathStop = "\"'<>|`，。；：、！？)\\]}】》";
const char *const kBoundary = "\\s\"'`（(【\\[、，。：:=*>";

// 一段相对路径：至少一个「以 / 结尾的目录段」+ 文件名。全角括号是合法的
// 目录名字符；「从括号中间切开」的半截在下面按边界字符另外挡。
const char *const kRelSegments =
    "(?:[^\\s\"'<>|`/，。；：、！？)\\]}】》]{1,120}/){1,10}"
    "[^\\s\"'<>|`/，。；：、！？)\\]}】》]{1,120}";

// 统一成绝对路径、'/' 分隔。相对路径用 baseDir 补；baseDir 为空就不认相对路径。
QString absoluteOf(QString p, const QString &baseDir) {
    p.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (p.isEmpty() || p.startsWith(QLatin1Char('~'))) {
        return QString();
    }
    if (QDir::isAbsolutePath(p)) {
        return QDir::cleanPath(p);
    }
    if (baseDir.isEmpty()) {
        return QString();
    }
    return QDir::cleanPath(QDir(baseDir).filePath(p));
}

}  // namespace

QStringList mentionedPaths(const QString &text, const QString &baseDir) {
    if (text.isEmpty()) {
        return QStringList();
    }
    // file:/// 前缀抹掉、percent 解码：之后 URI 与裸路径是同一套规则。
    QString scan = decodeFileUriPath(text);

    struct Hit {
        int at = 0;
        QString path;
    };
    QVector<Hit> hits;
    QSet<QString> seen;
    const auto add = [&](int at, const QString &cand) {
        const QString abs = absoluteOf(cand, baseDir);
        if (abs.isEmpty() || seen.contains(abs)) {
            return;
        }
        seen.insert(abs);
        hits.append({at, abs});
    };
    // 认过的区间用空格抹掉（保留换行）：后面的规则不会在同一段上再切出半截。
    const auto blank = [&scan](int from, int to) {
        for (int i = from; i < to && i < scan.size(); ++i) {
            if (scan.at(i) != QLatin1Char('\n') && scan.at(i) != QLatin1Char('\r')) {
                scan[i] = QLatin1Char(' ');
            }
        }
    };

    // ① Markdown 链接的尖括号写法 `[文字](<目标>)`：路径里有空格或括号时宿主
    //    （DSH）按 CommonMark 这么写。目标整体取出来，不受括号/空格规则干扰。
    static const QRegularExpression angleRe(
        QString::fromUtf8(R"(\]\(\s*<([^<>\r\n]+)>)"));
    {
        QRegularExpressionMatchIterator it = angleRe.globalMatch(scan);
        QVector<QPair<int, int>> spans;
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            const QString cand = m.captured(1).trimmed();
            if (shareableExt(cand)) {
                add(m.capturedStart(1), cand);
            }
            spans.append({m.capturedStart(1), m.capturedEnd(1)});
        }
        for (const auto &s : spans) {
            blank(s.first, s.second);
        }
    }

    // ② 绝对路径：盘符开头（正/反斜杠都认），允许空格与全/半角括号。
    static const QRegularExpression absRe = [] {
        const QString pattern =
            QStringLiteral("(?:^|[") + QString::fromUtf8(kBoundary) +
            QStringLiteral("])([A-Za-z]:[\\\\/][^") + QString::fromUtf8(kPathStop) +
            QStringLiteral("\\r\\n]{0,180})\\.(%1)(?![A-Za-z0-9])");
        return QRegularExpression(pattern.arg(shareableExtPattern()));
    }();
    {
        QRegularExpressionMatchIterator it = absRe.globalMatch(scan);
        QVector<QPair<int, int>> spans;
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            // 全角闭括号在路径字符里（目录名可以带），落在末尾的不属于路径。
            QString base = m.captured(1);
            while (base.endsWith(QChar(u'）')) || base.endsWith(QChar(u'】')) ||
                   base.endsWith(QChar(u'》')) || base.endsWith(QLatin1Char(' '))) {
                base.chop(1);
            }
            if (!base.isEmpty()) {
                add(m.capturedStart(1), base + QLatin1Char('.') + m.captured(2));
            }
            spans.append({m.capturedStart(1), m.capturedEnd(2)});
        }
        for (const auto &s : spans) {
            blank(s.first, s.second);
        }
    }

    // ③ 工作区相对路径（`产物/OS8成品/凝蓝_OS8.hwt`）：要用会话工作目录补成绝对。
    if (!baseDir.isEmpty()) {
        static const QRegularExpression relRe = [] {
            const QString pattern =
                QStringLiteral("(?:^|[") + QString::fromUtf8(kBoundary) + QStringLiteral("])(")
                + QString::fromUtf8(kRelSegments) +
                QStringLiteral(")\\.(%1)(?![A-Za-z0-9])");
            return QRegularExpression(pattern.arg(shareableExtPattern()));
        }();
        QRegularExpressionMatchIterator it = relRe.globalMatch(scan);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            const int start = m.capturedStart(1);
            QString cand = m.captured(1) + QLatin1Char('.') + m.captured(2);
            // 边界是左括号、第一段又以右括号收尾 ＝ 从括号中间切出来的半截
            // （「（时钟居中）/…」），不是路径起点。
            if (start > 0) {
                const QChar prev = scan.at(start - 1);
                const int slash = cand.indexOf(QLatin1Char('/'));
                const QString firstSeg = cand.left(slash < 0 ? cand.size() : slash);
                if ((prev == QChar(u'（') && firstSeg.endsWith(QChar(u'）'))) ||
                    (prev == QLatin1Char('(') && firstSeg.endsWith(QLatin1Char(')')))) {
                    continue;
                }
            }
            add(start, cand);
        }
    }

    std::sort(hits.begin(), hits.end(),
              [](const Hit &a, const Hit &b) { return a.at < b.at; });
    QStringList out;
    for (const Hit &h : hits) {
        out.append(h.path);
    }
    return out;
}

QStringList mentionedAbsPaths(const QString &text) {
    return mentionedPaths(text);
}

QByteArray contentTypeFor(const QString &path) {
    // 与安卓 libcore MimeUtils 的登记名一致：类型 ↔ 扩展名互相认得，系统才不改名。
    static const QHash<QString, QByteArray> kMime = {
        {QStringLiteral("png"), QByteArrayLiteral("image/png")},
        {QStringLiteral("jpg"), QByteArrayLiteral("image/jpeg")},
        {QStringLiteral("jpeg"), QByteArrayLiteral("image/jpeg")},
        {QStringLiteral("gif"), QByteArrayLiteral("image/gif")},
        {QStringLiteral("webp"), QByteArrayLiteral("image/webp")},
        {QStringLiteral("bmp"), QByteArrayLiteral("image/bmp")},
        {QStringLiteral("svg"), QByteArrayLiteral("image/svg+xml")},
        {QStringLiteral("ico"), QByteArrayLiteral("image/x-icon")},
        {QStringLiteral("mp4"), QByteArrayLiteral("video/mp4")},
        {QStringLiteral("mov"), QByteArrayLiteral("video/quicktime")},
        {QStringLiteral("webm"), QByteArrayLiteral("video/webm")},
        {QStringLiteral("mkv"), QByteArrayLiteral("video/x-matroska")},
        {QStringLiteral("mp3"), QByteArrayLiteral("audio/mpeg")},
        {QStringLiteral("wav"), QByteArrayLiteral("audio/x-wav")},
        {QStringLiteral("m4a"), QByteArrayLiteral("audio/mp4")},
        {QStringLiteral("pdf"), QByteArrayLiteral("application/pdf")},
        {QStringLiteral("txt"), QByteArrayLiteral("text/plain")},
        {QStringLiteral("md"), QByteArrayLiteral("text/markdown")},
        {QStringLiteral("doc"), QByteArrayLiteral("application/msword")},
        {QStringLiteral("xls"),
         QByteArrayLiteral("application/vnd.ms-excel")},
        {QStringLiteral("ppt"),
         QByteArrayLiteral("application/vnd.ms-powerpoint")},
        {QStringLiteral("docx"),
         QByteArrayLiteral("application/vnd.openxmlformats-officedocument."
                           "wordprocessingml.document")},
        {QStringLiteral("xlsx"),
         QByteArrayLiteral("application/vnd.openxmlformats-officedocument."
                           "spreadsheetml.sheet")},
        {QStringLiteral("pptx"),
         QByteArrayLiteral("application/vnd.openxmlformats-officedocument."
                           "presentationml.presentation")},
        {QStringLiteral("zip"), QByteArrayLiteral("application/zip")},
        {QStringLiteral("7z"),
         QByteArrayLiteral("application/x-7z-compressed")},
        {QStringLiteral("rar"),
         QByteArrayLiteral("application/x-rar-compressed")},
        {QStringLiteral("apk"),
         QByteArrayLiteral("application/vnd.android.package-archive")},
    };
    const QString ext = QFileInfo(path).suffix().toLower();
    const auto it = kMime.constFind(ext);
    if (it != kMime.constEnd()) {
        return it.value();
    }
    // 系统表里没有的类型（hwt / hap / hsp …）：声明一个查不到对应扩展名的私有
    // 类型。声明 octet-stream 或 text/plain 会被下载器当成「通用类型」再处理。
    if (ext.isEmpty() || !ext.at(0).isLetterOrNumber()) {
        return QByteArrayLiteral("application/octet-stream");
    }
    return QByteArrayLiteral("application/x-") + ext.toUtf8();
}

bool absPathAllowed(const QString &abs) {
    static const QStringList kDeny = {
        QStringLiteral("/windows/"),   QStringLiteral("/program files"),
        QStringLiteral("/programdata/"), QStringLiteral("/appdata/"),
        QStringLiteral("/system volume information/"),
        QStringLiteral("/$recycle.bin/")};
    const QString lower = abs.toLower();
    for (const QString &d : kDeny) {
        if (lower.contains(d)) {
            return false;
        }
    }
    return true;
}

QJsonArray chatFiles(const QStringList &presented, const QString &text,
                     const QString &root, const QString &scopeRoot) {
    QJsonArray out;
    QSet<QString> seen;
    QStringList candidates = presented;
    candidates += mentionedPaths(text, root);
    // scope=project 的链接在 /m/file 里会按这个目录拼回去（页面带的 project /
    // 待办卡的项目）。只有它与文件真正所在的目录对得上才出 rel。
    QString scopeCanon;
    if (!scopeRoot.isEmpty() && QFileInfo(scopeRoot).isDir()) {
        scopeCanon =
            QDir::fromNativeSeparators(QDir(scopeRoot).canonicalPath());
    }
    for (const QString &candidate : candidates) {
        if (out.size() >= 8) {
            break;
        }
        QString p = QDir::fromNativeSeparators(candidate.trimmed());
        if (p.isEmpty()) {
            continue;
        }
        if (QFileInfo(p).isAbsolute()) {
            p = QDir::cleanPath(p);
        } else if (!root.isEmpty()) {
            p = QDir::cleanPath(QDir(root).filePath(p));
        } else {
            continue;  // 相对路径但不知道工作区在哪：不猜
        }
        const QFileInfo fi(p);
        if (!fi.isFile()) {
            continue;
        }
        // canonical：符号链接指向别处的文件，按它真正所在的位置判作用域与禁区。
        const QString canon =
            QDir::fromNativeSeparators(fi.canonicalFilePath());
        if (canon.isEmpty() || !shareableFile(canon)) {
            continue;
        }
        const QString key = canon.toLower();
        if (seen.contains(key)) {
            continue;
        }
        QJsonObject entry{{QStringLiteral("name"), fi.fileName()},
                          {QStringLiteral("size"), static_cast<double>(fi.size())}};
        if (!scopeCanon.isEmpty() &&
            canon.startsWith(scopeCanon + QLatin1Char('/'), Qt::CaseInsensitive)) {
            entry.insert(QStringLiteral("rel"), canon.mid(scopeCanon.size() + 1));
        } else {
            if (!absPathAllowed(canon)) {
                continue;
            }
            entry.insert(QStringLiteral("abs"), canon);
        }
        seen.insert(key);
        out.append(entry);
    }
    return out;
}

}  // namespace FileRefs
