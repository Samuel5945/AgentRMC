#include "core/FileRefs.h"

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
