#include "core/FileRefs.h"

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>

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

QStringList mentionedAbsPaths(const QString &text) {
    if (text.isEmpty()) {
        return QStringList();
    }
    // 扩展名按长度倒序拼进正则：QSet 的遍历顺序是不确定的，若 `doc` 排在 `docx`
    // 前面，`a.docx` 会先匹配到 `doc`、再被 `(?![A-Za-z0-9])` 拒掉，整条就丢了。
    static const QString extList = [] {
        QStringList exts(kShareableExt.values());
        std::sort(exts.begin(), exts.end(), [](const QString &a, const QString &b) {
            return a.size() != b.size() ? a.size() > b.size() : a < b;
        });
        return exts.join(QLatin1Char('|'));
    }();
    // 两个捕获组：① 不含扩展名的路径 ② 扩展名本身。
    // 以前只有一个组，`\.(?:ext)` 把扩展名吃在组外，返回的路径就没有 `.hwt` /
    // `.mp4` —— 后面 shareableExt / resolveMentionedPath 一律按「无后缀」处理，
    // 于是产物面板里「正文提到的项目外产物」永远是空的（2026-11-25 一并修掉）。
    static const QRegularExpression re(
        QStringLiteral("(?:^|[\\s\"'`（(【\\[、，。：:])"
                       "([A-Za-z]:[\\\\/][^\"'<>|`\\r\\n，。；：、！？)\\]}】》]"
                       "{0,180})\\.(%1)(?![A-Za-z0-9])")
            .arg(extList));
    QStringList out;
    QSet<QString> seen;
    const QString scan = decodeFileUriPath(text);
    QRegularExpressionMatchIterator it = re.globalMatch(scan);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        QString p = m.captured(1) + QLatin1Char('.') + m.captured(2);
        p.replace(QLatin1Char('\\'), QLatin1Char('/'));
        if (!seen.contains(p)) {
            seen.insert(p);
            out.append(p);
        }
    }
    return out;
}

}  // namespace FileRefs
