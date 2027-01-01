#include "AppPage.h"

#include "core/ThemeManager.h"
#include "core/AppLauncher.h"
#include "core/Profiles.h"
#include "core/ShellIcon.h"
#include "core/SystemControl.h"
#include "ui/ToggleSwitch.h"

#include <QAbstractItemView>
#include <QDialog>
#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileIconProvider>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPolygonF>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QStandardPaths>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector>

#include <climits>
#include <functional>

namespace {

// 底部汇总文案：Qt 页和 WebView 外壳共用，别让两处各写一份。只保留数量，
// 用法说明放 tooltip（appSummaryTip）。
QString appSummaryText(int installed, int total) {
    return QString::fromUtf8("找到 %1 / %2 个").arg(installed).arg(total);
}

// 头部纯图标按钮的线性图标（16px 网格按 size 缩放，线宽随尺寸放大、圆头
// 圆角，和页面其它 inline SVG 图标同一套笔触）；颜色跟主题 token，切主题/
// 编辑态都会重取。
QIcon appHeaderIcon(const QString &kind, const QColor &color, int size = 18) {
    const int px = qMax(12, size);
    QPixmap pm(px * 2, px * 2);
    pm.setDevicePixelRatio(2.0);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.scale(px / 16.0, px / 16.0);
    p.setPen(QPen(color, px * 0.115, Qt::SolidLine, Qt::RoundCap,
                  Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    if (kind == QStringLiteral("add")) {
        // 加号略粗一档：主按钮上的图标要在小尺寸里也压得住。
        p.setPen(QPen(color, px * 0.135, Qt::SolidLine, Qt::RoundCap,
                      Qt::RoundJoin));
        p.drawLine(QPointF(8.0, 3.4), QPointF(8.0, 12.6));
        p.drawLine(QPointF(3.4, 8.0), QPointF(12.6, 8.0));
    } else if (kind == QStringLiteral("check")) {
        QPainterPath path;
        path.moveTo(3.1, 8.3);
        path.lineTo(6.6, 11.8);
        path.lineTo(13.4, 4.3);
        p.drawPath(path);
    } else if (kind == QStringLiteral("edit")) {
        // 方框 + 铅笔（edit-square）：比单根细铅笔占满更多视觉面积。
        QPainterPath frame;
        frame.moveTo(7.2, 2.9);
        frame.lineTo(4.7, 2.9);
        frame.quadTo(3.1, 2.9, 3.1, 4.5);
        frame.lineTo(3.1, 11.2);
        frame.quadTo(3.1, 12.8, 4.7, 12.8);
        frame.lineTo(11.4, 12.8);
        frame.quadTo(13.0, 12.8, 13.0, 11.2);
        frame.lineTo(13.0, 8.8);
        p.drawPath(frame);
        QPainterPath pencil;
        pencil.moveTo(11.9, 2.1);
        pencil.lineTo(14.0, 4.2);
        pencil.lineTo(7.3, 10.8);
        pencil.lineTo(4.5, 11.5);
        pencil.lineTo(5.2, 8.7);
        pencil.closeSubpath();
        p.drawPath(pencil);
    } else if (kind == QStringLiteral("refresh") ||
               kind == QStringLiteral("restore")) {
        QPolygonF arrow;
        if (kind == QStringLiteral("refresh")) {
            p.drawArc(QRectF(3.4, 3.4, 9.2, 9.2), 45 * 16, 270 * 16);
            arrow << QPointF(13.6, 3.2) << QPointF(13.6, 6.9)
                  << QPointF(9.9, 3.2);
        } else {
            p.drawArc(QRectF(3.4, 3.4, 9.2, 9.2), 225 * 16, 270 * 16);
            arrow << QPointF(2.4, 3.2) << QPointF(6.1, 3.2)
                  << QPointF(2.4, 6.9);
        }
        p.setBrush(color);
        p.setPen(Qt::NoPen);
        p.drawPolygon(arrow);
    }
    return QIcon(pm);
}

QString appSummaryTip(int installed, int total) {
    return QString::fromUtf8(
               "本机找到 %1 / %2 个 · 语音启动要用本地识别（SenseVoice / Qwen3）；"
               "转发热键时语音交给前台应用。想用手上的遥控器，"
               "可以在「按键映射」里把「打开 xx」设成某个键的单击 / 双击 / 长按。")
        .arg(installed)
        .arg(total);
}

// 卡片上的状态短文案：默认来源（开始菜单 / Windows 应用）和普通自定义应用
// 都不画，避免每张卡下重复状态字；只保留「没装」「网址」这类非默认例外态。
// 完整来源始终放 tooltip。
QString appStateShort(const AppEntry &entry, const AppTarget &target) {
    Q_UNUSED(entry);
    if (!target.found) {
        return QString::fromUtf8("没装");
    }
    if (target.kind == QStringLiteral("url")) {
        return QString::fromUtf8("网址");
    }
    return {};
}

QString appBadgeObjectName(const QString &state, bool found) {
    if (!found) {
        return QStringLiteral("appBadgeMiss");
    }
    if (state == QString::fromUtf8("网址")) {
        return QStringLiteral("appBadgeAccent");
    }
    return QStringLiteral("appBadge");
}

QString appStateTip(const AppEntry &entry, const AppTarget &target) {
    if (!target.found) {
        return QString::fromUtf8("开始菜单里没有这个应用的快捷方式");
    }
    if (!entry.customPath.isEmpty()) {
        return entry.customPath;
    }
    return target.detail.isEmpty() ? target.target : target.detail;
}

QStringList parseAliasList(const QJsonValue &value) {
    QStringList out;
    const auto add = [&out](const QString &raw) {
        for (const QString &alias :
             raw.split(QRegularExpression(QStringLiteral("[\\s,，]+")),
                       Qt::SkipEmptyParts)) {
            const QString text = alias.trimmed();
            if (!text.isEmpty() && !out.contains(text)) {
                out << text;
            }
        }
    };
    if (value.isString()) {
        add(value.toString());
    } else if (value.isArray()) {
        for (const QJsonValue &item : value.toArray()) {
            if (item.isString()) {
                add(item.toString());
            }
        }
    }
    return out;
}

QString sourceLabel(const QString &source) {
    if (source == QStringLiteral("startmenu")) {
        return QString::fromUtf8("开始菜单");
    }
    if (source == QStringLiteral("desktop")) {
        return QString::fromUtf8("桌面");
    }
    return {};
}

// 原生添加对话框的来源列表行：名称主行 + 小字截断路径 + 分组标签；选中行
// 高亮并显示「✓ 已选」，与 Web 端弹层保持同一套信息层级。
class AppSourceDelegate final : public QStyledItemDelegate {
public:
    explicit AppSourceDelegate(QObject *parent = nullptr)
        : QStyledItemDelegate(parent) {}

    static QFont nameFont(const QFont &base) {
        QFont f = base;
        f.setPixelSize(qMax(10, ThemeManager::scaledPx(11)));
        f.setWeight(QFont::DemiBold);
        return f;
    }
    static QFont smallFont(const QFont &base) {
        QFont f = base;
        f.setPixelSize(qMax(9, ThemeManager::scaledPx(9.5)));
        return f;
    }
    static int rowHeight(const QFont &base) {
        return 8 + QFontMetrics(nameFont(base)).height() +
               QFontMetrics(smallFont(base)).height() + 2;
    }

    QSize sizeHint(const QStyleOptionViewItem &option,
                   const QModelIndex &index) const override {
        Q_UNUSED(index);
        return QSize(220, rowHeight(option.font));
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        const auto tok = [](const QString &name, const QColor &fallback) {
            const QColor color = ThemeManager::instance().color(name);
            return color.isValid() ? color : fallback;
        };
        const bool selected = option.state & QStyle::State_Selected;
        const bool hover = option.state & QStyle::State_MouseOver;
        const QRect r = option.rect.adjusted(2, 1, -2, -1);
        if (selected) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(tok(QStringLiteral("a26"),
                                  QColor(79, 140, 255, 26)));
            painter->drawRoundedRect(r, 7, 7);
            painter->setBrush(Qt::NoBrush);
            painter->setPen(QPen(tok(QStringLiteral("a64"),
                                     QColor(79, 140, 255, 64)),
                                 1.0));
            painter->drawRoundedRect(QRectF(r).adjusted(0.5, 0.5, -0.5, -0.5),
                                     7, 7);
        } else if (hover) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(tok(QStringLiteral("w6"),
                                  QColor(128, 128, 128, 20)));
            painter->drawRoundedRect(r, 7, 7);
        }
        const QString name = index.data(Qt::DisplayRole).toString();
        const QString path = index.data(Qt::UserRole).toString();
        const QString folder = index.data(Qt::UserRole + 1).toString();
        const QColor text =
            tok(QStringLiteral("text"), option.palette.color(QPalette::Text));
        const QColor muted =
            tok(QStringLiteral("muted2"), option.palette.color(QPalette::Text));
        const QColor accent =
            tok(QStringLiteral("accent"), QColor(79, 140, 255));
        const QFont nf = nameFont(option.font);
        const QFont sf = smallFont(option.font);
        const QFontMetrics nfm(nf);
        const QFontMetrics sfm(sf);
        const int padX = 8;
        const int right = r.right() - padX;
        int nameRight = right;
        if (!folder.isEmpty()) {
            const int tagW = qMin(sfm.horizontalAdvance(folder) + 12,
                                  qMax(40, r.width() / 2));
            const QRect tr(right - tagW, r.top() + 4, tagW,
                           sfm.height() + 2);
            painter->setPen(QPen(selected
                                     ? tok(QStringLiteral("a64"),
                                           QColor(79, 140, 255, 64))
                                     : tok(QStringLiteral("w14"),
                                           QColor(128, 128, 128, 28)),
                                 1.0));
            painter->setBrush(selected
                                  ? Qt::NoBrush
                                  : tok(QStringLiteral("w6"),
                                        QColor(128, 128, 128, 16)));
            painter->drawRoundedRect(QRectF(tr).adjusted(0.5, 0.5, -0.5, -0.5),
                                     5, 5);
            painter->setFont(sf);
            painter->setPen(selected ? accent : muted);
            painter->drawText(tr.adjusted(5, 0, -5, 0),
                              Qt::AlignVCenter | Qt::AlignLeft,
                              sfm.elidedText(folder, Qt::ElideRight,
                                             qMax(0, tr.width() - 10)));
            nameRight = tr.left() - 6;
        }
        const QRect nr(r.left() + padX, r.top() + 4,
                       qMax(0, nameRight - (r.left() + padX)), nfm.height());
        painter->setFont(nf);
        painter->setPen(text);
        painter->drawText(nr, Qt::AlignVCenter | Qt::AlignLeft,
                          nfm.elidedText(name, Qt::ElideRight, nr.width()));
        int pathRight = right;
        if (selected) {
            const QString sel = QString::fromUtf8("✓ 已选");
            const int sw = sfm.horizontalAdvance(sel);
            const QRect sr(right - sw, r.bottom() - sfm.height() - 4, sw,
                           sfm.height());
            painter->setFont(sf);
            painter->setPen(accent);
            painter->drawText(sr, Qt::AlignVCenter | Qt::AlignRight, sel);
            pathRight = sr.left() - 6;
        }
        const QRect pr(r.left() + padX, r.bottom() - sfm.height() - 4,
                       qMax(0, pathRight - (r.left() + padX)), sfm.height());
        painter->setFont(sf);
        painter->setPen(muted);
        painter->drawText(pr, Qt::AlignVCenter | Qt::AlignLeft,
                          sfm.elidedText(QDir::toNativeSeparators(path),
                                         Qt::ElideMiddle, pr.width()));
        painter->restore();
    }
};

constexpr int kIconPx = 40;          // 卡片图标边长
constexpr int kWebIconPx = 128;      // 手机页图标请求的边长：50 CSS px × 高 DPI 屏
constexpr int kCardMinWidth = 84;    // 瀑布流单卡最小宽
constexpr int kCardMaxWidth = 112;   // 单卡最大宽，避免卡片被拉得又宽又大
constexpr int kCardMaxColumns = 12;  // 宽屏上限

// —— 图标瀑布流布局 ——
// 每张卡高度随名字/状态行数变化，普通 QVBoxLayout 会把卡片顶对齐成等高网格，
// 这里按「最短列优先」手动摆位，做出真正的瀑布流。列数随可用宽度变化。
class MasonryLayout : public QLayout {
public:
    explicit MasonryLayout(QWidget *parent = nullptr) : QLayout(parent) {}
    ~MasonryLayout() override { qDeleteAll(items_); }

    void addItem(QLayoutItem *item) override {
        if (item != nullptr) {
            items_.append(item);
            cachedValid_ = false;
            invalidate();
        }
    }
    int count() const override { return items_.size(); }
    QLayoutItem *itemAt(int index) const override {
        return (index >= 0 && index < items_.size()) ? items_.at(index) : nullptr;
    }
    QLayoutItem *takeAt(int index) override {
        if (index < 0 || index >= items_.size()) {
            return nullptr;
        }
        cachedValid_ = false;
        return items_.takeAt(index);
    }
    QSize sizeHint() const override {
        return cachedValid_ ? cached_ : roughSize(geometry_.width());
    }
    QSize minimumSize() const override {
        return cachedValid_ ? cached_ : roughSize(geometry_.width());
    }
    QSize maximumSize() const override { return QSize(16777215, 16777215); }
    int spacing() const override { return spacing_; }
    void setSpacing(int space) override {
        spacing_ = space;
        cachedValid_ = false;
    }

protected:
    // Qt6 里 QLayout 没有 doLayout()，自定义布局覆写 setGeometry() 摆位。
    void setGeometry(const QRect &rect) override {
        QLayout::setGeometry(rect);
        geometry_ = rect;
        arrange();
    }

private:
    void arrange() {
        QRect area = contentsRect();
        if (area.width() <= 0) {
            return;
        }
        const int cols = columnCount(area.width());
        const int cardW = cardWidth(area.width(), cols);
        if (cardW <= 0) {
            return;
        }
        QVector<int> colH(cols, 0);
        for (QLayoutItem *item : items_) {
            if (item == nullptr) {
                continue;
            }
            QWidget *wgt = item->widget();
            int h = 0;
            if (wgt != nullptr) {
                // 先按目标列宽约束，让卡片内部的文字折行算出真实高度。
                wgt->setFixedWidth(cardW);
                wgt->adjustSize();
                h = wgt->height();
            }
            if (h <= 0) {
                h = item->sizeHint().height();
            }
            int c = 0;
            for (int i = 1; i < cols; ++i) {
                if (colH[i] < colH[c]) {
                    c = i;
                }
            }
            const int x = area.left() + c * (cardW + spacing_);
            const int y = area.top() + colH[c];
            item->setGeometry(QRect(x, y, cardW, h));
            colH[c] += h + spacing_;
        }
        int maxH = 0;
        for (int h : colH) {
            maxH = qMax(maxH, h);
        }
        cached_ = QSize(area.width(), qMax(0, maxH - spacing_));
        cachedValid_ = true;
        update();
    }

    int columnCount(int width) const {
        if (width <= 0) {
            return 1;
        }
        const int n = qMax(1, items_.size());
        int bestCols = qBound(1, (width + spacing_) / (kCardMinWidth + spacing_),
                              kCardMaxColumns);
        int bestScore = INT_MAX;
        for (int cols = 1; cols <= kCardMaxColumns; ++cols) {
            if (cols > n) {
                break;
            }
            const int cardW = cardWidth(width, cols);
            if (cardW <= 0) {
                continue;
            }
            if (cols > 1 && cardW < kCardMinWidth) {
                continue;
            }
            if (cardW > kCardMaxWidth && cols < kCardMaxColumns) {
                continue;
            }
            const int rows = (n + cols - 1) / cols;
            const int leftover = rows * cols - n;
            // 优先让最后一行不剩太多空位，其次让卡宽靠近紧凑的 ~100px。
            const int score = leftover * 1000 + qAbs(cardW - 100);
            if (score < bestScore) {
                bestScore = score;
                bestCols = cols;
            }
        }
        return bestCols;
    }
    int cardWidth(int width, int cols) const {
        return (width - (cols - 1) * spacing_) / cols;
    }
    // 缓存未建立时的粗算（不改动子控件宽度），仅用于首帧尺寸提示；
    // arrange() 完成后会用精确值覆盖。
    QSize roughSize(int width) const {
        if (width <= 0) {
            return QSize(0, 0);
        }
        const int cols = columnCount(width);
        const int cardW = cardWidth(width, cols);
        if (cardW <= 0) {
            return QSize(0, 0);
        }
        QVector<int> colH(cols, 0);
        for (const QLayoutItem *item : items_) {
            if (item == nullptr) {
                continue;
            }
            const int h = qMax(0, item->sizeHint().height());
            int c = 0;
            for (int i = 1; i < cols; ++i) {
                if (colH[i] < colH[c]) {
                    c = i;
                }
            }
            colH[c] += h + spacing_;
        }
        int maxH = 0;
        for (int h : colH) {
            maxH = qMax(maxH, h);
        }
        return QSize(width, qMax(0, maxH - spacing_));
    }

    QVector<QLayoutItem *> items_;
    QRect geometry_;
    int spacing_ = 8;
    mutable QSize cached_;
    mutable bool cachedValid_ = false;
};

// 可点击的卡片：普通态整卡点一下启动应用（按钮类子控件会自己吃掉点击，
// 不会误触发）；编辑态由 AppPage 把 clickable 置 false，卡片不再启动。
class AppCard : public QFrame {
public:
    using LaunchFn = std::function<void()>;
    explicit AppCard(const LaunchFn &launch, bool clickable,
                     QWidget *parent = nullptr)
        : QFrame(parent), launch_(launch), clickable_(clickable) {
        setObjectName("appCard");
        setCursor(clickable ? Qt::PointingHandCursor : Qt::ArrowCursor);
        setAttribute(Qt::WA_Hover, true);
    }

protected:
    void mousePressEvent(QMouseEvent *event) override {
        if (clickable_ && event->button() == Qt::LeftButton && launch_) {
            launch_();
            return;
        }
        QFrame::mousePressEvent(event);
    }

private:
    LaunchFn launch_;
    bool clickable_ = false;
};

// 内置应用表里某些商店应用的系统图标根本取不到（Win10 老栈对 AUMID
// 枚举/解析全部失败），改用随包资源图标：id -> qrc 路径。
QString bundledIconPath(const AppEntry &entry) {
    if (entry.id == QStringLiteral("codex")) {
        return QStringLiteral(":/icons/app-codex.png");
    }
    // 壁纸引擎是用户自定义项：slug 带中文编码、不同机器路径不同，按名字认。
    if (entry.id.startsWith(QStringLiteral("custom:")) &&
        entry.name.contains(QString::fromUtf8("壁纸引擎"))) {
        return QStringLiteral(":/icons/app-wallpaper-engine.png");
    }
    return {};
}

// 图标解析用真实路径（exe / .lnk / 自定义路径）；URL 和没装没有路径。
QString targetPathForIcon(const AppEntry &entry, const AppTarget &target) {
    if (target.found &&
        (target.kind == QStringLiteral("shortcut") ||
         target.kind == QStringLiteral("exe"))) {
        return target.target;
    }
    if (!entry.customPath.isEmpty() &&
        !entry.customPath.contains(QStringLiteral("://"))) {
        return entry.customPath;
    }
    return {};
}

// 真实文件图标走 ShellIcon：.lnk 取其原始图标（不含快捷方式小箭头），其余走 Shell 位图。
QIcon shellIconFor(const AppEntry &entry, const AppTarget &target) {
    const QString path = targetPathForIcon(entry, target);
    if (!path.isEmpty() && QFileInfo::exists(path)) {
        return ShellIcon::fromPath(path);
    }
    return {};
}

// 取应用图标：随包资源优先（Codex / 壁纸引擎），商店应用走 AppsFolder；
// 文件路径图标由 rebuild 走 ShellIcon → QFileIconProvider 两级兜底。
QIcon appIconFor(const AppEntry &entry, const AppTarget &target) {
    const QString bundled = bundledIconPath(entry);
    if (!bundled.isEmpty()) {
        const QIcon icon(bundled);
        if (!icon.isNull()) {
            return icon;
        }
    }
    // Windows 商店应用：没有文件路径，经 shell:AppsFolder 枚举按名字取。
    if (target.found && target.kind == QStringLiteral("aumid")) {
        const QIcon big = ShellIcon::fromAumid(target.target);
        if (!big.isNull()) {
            return big;
        }
    }
    return {};
}

// 通用图标：网址=地球、Windows 应用=方块、没装=虚线占位。
// 按主题色现画，不做缓存；换主题时随 themeChanged 重画。
QIcon fallbackAppIcon(const AppEntry &entry, const AppTarget &target) {
    Q_UNUSED(entry);
    const QString kind =
        !target.found ? QStringLiteral("miss")
                      : (target.kind == QStringLiteral("url")
                             ? QStringLiteral("url")
                             : QStringLiteral("aumid"));
    // 画高分版：卡片用 pixmap(40) 缩下去，手机页直接取 128px，不糊。
    const int px = kWebIconPx;
    QPixmap pm(px, px);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QColor muted = ThemeManager::instance().color(QStringLiteral("muted"));
    const QColor faint = ThemeManager::instance().color(QStringLiteral("faint"));
    const QRectF r(px * 0.0375, px * 0.0375, px * 0.925, px * 0.925);
    p.setPen(QPen(muted, qMax(1.0, px * 0.055)));
    p.setBrush(Qt::NoBrush);
    if (kind == QStringLiteral("url")) {
        p.drawEllipse(r);
        p.drawEllipse(QRectF(r.center().x() - px * 0.2, r.top(),
                             px * 0.4, px * 0.925));
        p.drawLine(QPointF(r.center().x(), r.top() + px * 0.05),
                   QPointF(r.center().x(), r.bottom() - px * 0.05));
        p.drawLine(QPointF(r.left() + px * 0.05, r.center().y()),
                   QPointF(r.right() - px * 0.05, r.center().y()));
    } else if (kind == QStringLiteral("aumid")) {
        p.drawRoundedRect(r, px * 0.2, px * 0.2);
        p.drawRoundedRect(
            QRectF(r.left() + px * 0.22, r.top() + px * 0.28,
                   px * 0.56, px * 0.44),
            px * 0.1, px * 0.1);
    } else {
        QPen dash(faint, qMax(1.0, px * 0.055), Qt::DashLine);
        p.setPen(dash);
        p.drawRoundedRect(r, px * 0.2, px * 0.2);
        p.setPen(QPen(faint, qMax(1.0, px * 0.07)));
        p.drawLine(QPointF(r.center().x() - px * 0.12, r.center().y()),
                   QPointF(r.center().x() + px * 0.12, r.center().y()));
    }
    return QIcon(pm);
}

// 图标转 data URL，给 WebView 外壳直接当 <img src> 用。
QString iconDataUrl(const QIcon &icon) {
    const QPixmap pm = icon.pixmap(kIconPx, kIconPx);
    if (pm.isNull()) {
        return {};
    }
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (!pm.save(&buffer, "PNG")) {
        return {};
    }
    return QStringLiteral("data:image/png;base64,") +
           QString::fromLatin1(png.toBase64());
}

}  // namespace

AppPage::AppPage(ProfileStore *store, QWidget *parent)
    : QFrame(parent), store_(store) {
    setObjectName("card");

    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(18, 15, 16, 13);
    lay->setSpacing(9);

    auto *head = new QHBoxLayout;
    head->setSpacing(4);
    auto *title = new QLabel(QString::fromUtf8("应用启动"));
    title->setObjectName("cardTitle");
    restoreBtn_ = new QPushButton;
    restoreBtn_->setObjectName("appIconBtn");
    restoreBtn_->setCursor(Qt::PointingHandCursor);
    restoreBtn_->setFixedSize(30, 30);
    restoreBtn_->setToolTip(QString::fromUtf8(
        "恢复默认：把所有被隐藏的内置应用重新显示到应用页"));
    restoreBtn_->setAccessibleName(QString::fromUtf8("恢复默认"));
    restoreBtn_->setVisible(false);
    connect(restoreBtn_, &QPushButton::clicked, this, [this] { restoreHidden(); });
    rescanBtn_ = new QPushButton;
    rescanBtn_->setObjectName("appIconBtn");
    rescanBtn_->setCursor(Qt::PointingHandCursor);
    rescanBtn_->setFixedSize(30, 30);
    rescanBtn_->setToolTip(QString::fromUtf8("重新扫描开始菜单"));
    rescanBtn_->setAccessibleName(QString::fromUtf8("重新扫描"));
    connect(rescanBtn_, &QPushButton::clicked, this, [this] {
        AppLauncher::refreshCache();
        rebuild();
        emit changed();
    });
    addBtn_ = new QPushButton;
    addBtn_->setObjectName("appPrimaryIconBtn");
    addBtn_->setCursor(Qt::PointingHandCursor);
    addBtn_->setFixedSize(32, 32);
    addBtn_->setToolTip(QString::fromUtf8(
        "添加应用：从开始菜单 / 桌面直接挑，或手填名字和一个 "
        "exe/快捷方式/网址路径\n之后说「打开 名字」就能启动"));
    addBtn_->setAccessibleName(QString::fromUtf8("添加应用"));
    connect(addBtn_, &QPushButton::clicked, this, [this] { addCustomApp(); });
    editBtn_ = new QPushButton;
    editBtn_->setObjectName("appIconBtn");
    editBtn_->setCheckable(true);
    editBtn_->setCursor(Qt::PointingHandCursor);
    editBtn_->setFixedSize(30, 30);
    editBtn_->setToolTip(
        QString::fromUtf8("编辑应用：进入后可移除自定义应用或隐藏内置应用"));
    editBtn_->setAccessibleName(QString::fromUtf8("编辑"));
    connect(editBtn_, &QPushButton::clicked, this, [this] {
        editing_ = editBtn_->isChecked();
        updateHeaderIcons();
        rebuild();
    });
    head->addWidget(title);
    head->addStretch(1);
    head->addWidget(restoreBtn_);
    head->addWidget(rescanBtn_);
    head->addWidget(editBtn_);
    head->addSpacing(4);
    head->addWidget(addBtn_);
    lay->addLayout(head);
    lay->addSpacing(2);

    auto *hair = new QFrame;
    hair->setObjectName("mapHair");
    hair->setFixedHeight(1);
    lay->addWidget(hair);

    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *holder = new QWidget;
    holder->setObjectName("appHolder");
    rows_ = new MasonryLayout(holder);
    rows_->setContentsMargins(0, 0, 6, 0);
    rows_->setSpacing(8);
    scroll->setWidget(holder);
    lay->addWidget(scroll, 1);

    auto *foot = new QHBoxLayout;
    foot->setSpacing(8);
    summary_ = new QLabel;
    summary_->setObjectName("muted");
    summary_->setWordWrap(false);
    const QString tip = QStringLiteral(
        "开着：本地识别出的「打开 xx」直接启动应用，不再贴进输入框\n"
        "想把这句话原样打给 Agent，就关掉它");
    auto *voiceLabel = new QLabel(QStringLiteral("语音启动"));
    voiceLabel->setObjectName("muted");
    voiceLabel->setToolTip(tip);
    voiceSwitch_ = new ToggleSwitch(store_->uiBool("voice_launch", true));
    voiceSwitch_->setToolTip(tip);
    connect(voiceSwitch_, &ToggleSwitch::toggled, this, [this](bool on) {
        store_->setUiBool(QStringLiteral("voice_launch"), on);
    });
    foot->addWidget(summary_, 1, Qt::AlignVCenter);
    foot->addSpacing(6);
    foot->addWidget(voiceLabel, 0, Qt::AlignVCenter);
    foot->addWidget(voiceSwitch_, 0, Qt::AlignVCenter);
    const QString systemTip = QStringLiteral(
        "开着：说「音量调到 50」「亮度暗一点」「下一首」「关屏幕」直接执行，不再贴进输入框\n"
        "关机/重启/睡眠/休眠要再说一句「确认关机」这样的口令才动手\n"
        "分类开关在语音设置里；想把这句话原样打给 Agent，就关掉它");
    auto *systemLabel = new QLabel(QStringLiteral("语音系统控制"));
    systemLabel->setObjectName("muted");
    systemLabel->setToolTip(systemTip);
    systemSwitch_ = new ToggleSwitch(
        store_->uiBool(SystemControlSettings::masterKey(), true));
    systemSwitch_->setToolTip(systemTip);
    connect(systemSwitch_, &ToggleSwitch::toggled, this, [this](bool on) {
        store_->setUiBool(SystemControlSettings::masterKey(), on);
    });
    foot->addSpacing(10);
    foot->addWidget(systemLabel, 0, Qt::AlignVCenter);
    foot->addWidget(systemSwitch_, 0, Qt::AlignVCenter);
    lay->addLayout(foot);

    updateHeaderIcons();
    // 通用图标（网址 / Windows 应用 / 没装）是按主题色画的，换主题或切深浅
    // 色时颜色要跟着重画；真实文件图标不受影响，重画也无副作用。
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this,
            [this](const Theme &) {
                iconUrls_.clear();
                rebuild();
            });

    rebuild();
    // 首次启动不要卡在建窗：AppsFolder 枚举 + 真实图标解析推迟到事件循环
    // 空转时再做一次（卡片先出通用占位，随后进真实图标）。
    QTimer::singleShot(0, this, [this] { rebuild(); });
}

void AppPage::updateHeaderIcons() {
    const auto tokenColor = [](const QString &name, const QColor &fallback) {
        const QColor color = ThemeManager::instance().color(name);
        return color.isValid() ? color : fallback;
    };
    const QColor muted = tokenColor(QStringLiteral("muted"), QColor(128, 128, 128));
    const QColor accent =
        tokenColor(QStringLiteral("accent"), QColor(79, 140, 255));
    const QColor onAccent =
        tokenColor(QStringLiteral("on.accent"), QColor(255, 255, 255));
    if (restoreBtn_ != nullptr) {
        restoreBtn_->setIcon(
            appHeaderIcon(QStringLiteral("restore"), muted, 18));
        restoreBtn_->setIconSize(QSize(18, 18));
    }
    if (rescanBtn_ != nullptr) {
        rescanBtn_->setIcon(
            appHeaderIcon(QStringLiteral("refresh"), muted, 18));
        rescanBtn_->setIconSize(QSize(18, 18));
    }
    if (addBtn_ != nullptr) {
        addBtn_->setIcon(appHeaderIcon(QStringLiteral("add"), onAccent, 18));
        addBtn_->setIconSize(QSize(18, 18));
    }
    if (editBtn_ != nullptr) {
        editBtn_->setIcon(appHeaderIcon(
            editing_ ? QStringLiteral("check") : QStringLiteral("edit"),
            editing_ ? accent : muted, 19));
        editBtn_->setIconSize(QSize(19, 19));
        editBtn_->setAccessibleName(
            editing_ ? QString::fromUtf8("完成编辑") : QString::fromUtf8("编辑"));
        editBtn_->setToolTip(
            editing_ ? QString::fromUtf8("完成编辑，恢复点卡启动")
                     : QString::fromUtf8(
                           "编辑应用：进入后可移除自定义应用或隐藏内置应用"));
    }
}

void AppPage::rebuild() {
    while (QLayoutItem *item = rows_->takeAt(0)) {
        if (auto *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
    iconUrls_.clear();
    iconSources_.clear();
    webIconCache_.clear();
    // 版本号带进程启动时间做基底：重启后哪怕图标没变也会换 URL（浏览器对旧
    // URL 的 24h 缓存不会把改过的图标钉住），同一进程内 rebuild 再递增。
    if (iconRev_ == 0) {
        iconRev_ = QDateTime::currentMSecsSinceEpoch();
    }
    ++iconRev_;

    int installed = 0;
    const QVector<AppEntry> &catalog = AppLauncher::appPageCatalog();
    for (const AppEntry &entry : catalog) {
        const AppTarget target = AppLauncher::resolve(entry);
        if (target.found) {
            ++installed;
        }

        const bool custom = entry.id.startsWith(QStringLiteral("custom:"));
        // 图标解析优先级：随包资源 → 已解析缓存 → Shell 系统图标
        // → QFileIconProvider（非 .lnk 的 Qt 兜底）→ 通用占位。
        // .lnk 不交给 QFileIconProvider（它会叠快捷方式小箭头）；
        // ShellIcon 内部对 .lnk 已走 IconLocation / 目标 exe / GetImage 多级兜底。
        QIcon icon;
        const QString bundled = bundledIconPath(entry);
        if (!bundled.isEmpty()) {
            icon = QIcon(bundled);
        }
        if (icon.isNull()) {
            auto cached = iconCache_.constFind(entry.id);
            if (cached != iconCache_.constEnd()) {
                icon = cached.value();
            } else {
                icon = appIconFor(entry, target);  // 资源 + aumid
                if (icon.isNull()) {
                    // ShellIcon 失败（本线程 COM 态问题）也要记，避免每次重试。
                    const QIcon shell = shellIconFor(entry, target);
                    if (!shell.isNull()) {
                        icon = shell;
                    } else {
                        const QString path = targetPathForIcon(entry, target);
                        if (!path.isEmpty() && QFileInfo::exists(path) &&
                            !path.endsWith(QStringLiteral(".lnk"),
                                           Qt::CaseInsensitive)) {
                            QFileIconProvider provider;
                            const QIcon qtIcon = provider.icon(QFileInfo(path));
                            if (!qtIcon.isNull()) {
                                icon = qtIcon;
                            }
                        }
                    }
                }
                iconCache_.insert(entry.id, icon);
            }
        }
        if (icon.isNull()) {
            icon = fallbackAppIcon(entry, target);
        }
        iconUrls_.insert(entry.id, iconDataUrl(icon));
        iconSources_.insert(entry.id, icon);

        auto *card = new AppCard(
            [this, entry] {
                QString error;
                const bool ok = AppLauncher::launch(entry.id, &error);
                emit launched(entry.name, ok, error);
            },
            target.found && !editing_);

        auto *v = new QVBoxLayout(card);
        v->setContentsMargins(6, 6, 6, 7);
        v->setSpacing(4);

        // 图标行：图标居中；普通态不出现删除键，只有「编辑」模式才在右上角
        // 显示 ×（固定槽位占位，图标始终居中、不压图标）。
        auto *top = new QHBoxLayout;
        top->setContentsMargins(0, 0, 0, 0);
        top->setSpacing(0);
        top->addSpacing(24);
        top->addStretch(1);
        auto *iconLabel = new QLabel;
        iconLabel->setObjectName("appIcon");
        iconLabel->setFixedSize(kIconPx, kIconPx);
        iconLabel->setAlignment(Qt::AlignCenter);
        iconLabel->setPixmap(icon.pixmap(kIconPx, kIconPx));
        top->addWidget(iconLabel, 0, Qt::AlignCenter);
        top->addStretch(1);
        auto *delSlot = new QWidget;
        delSlot->setFixedSize(24, 24);
        auto *delLayout = new QVBoxLayout(delSlot);
        delLayout->setContentsMargins(0, 0, 0, 0);
        QPushButton *del = new QPushButton(QString::fromUtf8("×"));
        del->setObjectName("appDel");
        del->setCursor(Qt::PointingHandCursor);
        del->setFixedSize(24, 24);
        del->setVisible(editing_);
        const QString name = entry.name;
        if (custom) {
            del->setToolTip(QString::fromUtf8(
                "从自定义应用里移除（不影响应用本身）"));
            const QString path = entry.customPath;
            connect(del, &QPushButton::clicked, this,
                    [this, name, path] { removeCustomApp(name, path); });
        } else {
            del->setToolTip(QString::fromUtf8(
                "从应用页隐藏这个内置应用（可点「恢复默认」找回）"));
            const QString appId = entry.id;
            connect(del, &QPushButton::clicked, this,
                    [this, appId, name] { hideBuiltinApp(appId, name); });
        }
        delLayout->addWidget(del);
        top->addWidget(delSlot, 0, Qt::AlignRight | Qt::AlignTop);
        v->addLayout(top);

        auto *nameLabel = new QLabel(entry.name);
        nameLabel->setObjectName("appName");
        nameLabel->setAlignment(Qt::AlignCenter);
        nameLabel->setWordWrap(true);
        nameLabel->setTextInteractionFlags(Qt::NoTextInteraction);
        v->addWidget(nameLabel);

        const QString stateText = appStateShort(entry, target);
        if (!stateText.isEmpty()) {
            auto *state = new QLabel(stateText);
            state->setObjectName(appBadgeObjectName(stateText, target.found));
            state->setAlignment(Qt::AlignCenter);
            state->setTextInteractionFlags(Qt::NoTextInteraction);
            state->setToolTip(appStateTip(entry, target));
            v->addWidget(state, 0, Qt::AlignHCenter);
        }

        if (editing_) {
            card->setToolTip(QString::fromUtf8(
                "编辑模式：点右上角 × %1「%2」")
                                 .arg(custom ? QString::fromUtf8("移除自定义应用")
                                             : QString::fromUtf8("隐藏内置应用"),
                                      entry.name));
        } else if (target.found) {
            card->setToolTip(
                QString::fromUtf8("现在打开一次（语音说「打开 %1」同样有效）")
                    .arg(entry.name));
        } else {
            card->setToolTip(appStateTip(entry, target));
        }

        rows_->addWidget(card);
    }

    summary_->setText(appSummaryText(installed, catalog.size()));
    summary_->setToolTip(appSummaryTip(installed, catalog.size()));
    updateHeaderIcons();
    const QStringList hidden = AppLauncher::hiddenApps();
    if (restoreBtn_ != nullptr) {
        restoreBtn_->setVisible(!hidden.isEmpty());
        QStringList names;
        for (const QString &appId : hidden) {
            names << AppLauncher::nameOf(appId);
        }
        restoreBtn_->setToolTip(
            names.isEmpty()
                ? QString::fromUtf8("把所有被隐藏的内置应用重新显示到应用页")
                : QString::fromUtf8("恢复被隐藏的内置应用：%1")
                      .arg(names.join(QString::fromUtf8("、"))));
    }
}

void AppPage::persistCustomApps(const QJsonArray &apps) {
    store_->setUiArray(QStringLiteral("custom_apps"), apps);
    AppLauncher::setCustomApps(AppLauncher::parseCustomApps(apps));
    rebuild();
    emit changed();
}

void AppPage::persistHiddenApps(const QStringList &ids) {
    QJsonArray arr;
    QStringList clean;
    for (const QString &raw : ids) {
        const QString id = raw.trimmed();
        if (!id.isEmpty() && !clean.contains(id)) {
            clean << id;
            arr.append(id);
        }
    }
    store_->setUiArray(QStringLiteral("hidden_apps"), arr);
    AppLauncher::setHiddenApps(clean);
    rebuild();
    emit changed();
}

bool AppPage::addCustomEntry(const QString &rawName, const QString &rawPath,
                             const QStringList &rawAliases, QString *error) {
    const QString name = rawName.trimmed();
    const QString path = rawPath.trimmed();
    const auto fail = [error](const QString &message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (name.isEmpty() || path.isEmpty()) {
        return fail(QString::fromUtf8("名称和路径都要填。"));
    }
    QJsonArray apps = store_->uiArray(QStringLiteral("custom_apps"));
    for (const QJsonValue &value : apps) {
        if (value.toObject().value("name").toString().compare(
                name, Qt::CaseInsensitive) == 0) {
            return fail(QString::fromUtf8("已经有叫这个名字的自定义应用了。"));
        }
    }
    QJsonArray aliases;
    for (const QString &raw : rawAliases) {
        const QString alias = raw.trimmed();
        if (!alias.isEmpty() &&
            !aliases.contains(QJsonValue(alias))) {
            aliases.append(alias);
        }
    }
    QJsonObject entry{{QStringLiteral("name"), name},
                      {QStringLiteral("path"), path}};
    if (!aliases.isEmpty()) {
        entry[QStringLiteral("aliases")] = aliases;
    }
    apps.append(entry);
    persistCustomApps(apps);
    return true;
}

void AppPage::addCustomApp() {
    // 语音设置同款深色小对话框（布局/信息层级与 Web 端添加弹层保持一致）。
    QDialog dialog(this);
    dialog.setObjectName("voiceDialog");
    dialog.setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    dialog.setFixedWidth(500);

    auto *root = new QVBoxLayout(&dialog);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(8);

    auto *head = new QHBoxLayout;
    auto *title = new QLabel(QString::fromUtf8("添加自定义应用"));
    title->setObjectName("captureTitle");
    head->addWidget(title);
    head->addStretch(1);
    root->addLayout(head);

    // 紧凑来源栏：开始菜单 / 桌面页签 + 搜索框（清空按钮）+ 计数。
    auto *sourceBar = new QHBoxLayout;
    sourceBar->setSpacing(6);
    auto *startBtn = new QPushButton(QString::fromUtf8("开始菜单"));
    auto *deskBtn = new QPushButton(QString::fromUtf8("桌面"));
    for (QPushButton *btn : {startBtn, deskBtn}) {
        btn->setObjectName("ghostSmall");
        btn->setCursor(Qt::PointingHandCursor);
        btn->setCheckable(true);
        btn->setFixedHeight(30);
    }
    startBtn->setChecked(true);
    auto *filterEdit = new QLineEdit;
    filterEdit->setPlaceholderText(QString::fromUtf8("搜索名称或路径…"));
    filterEdit->setClearButtonEnabled(true);
    filterEdit->setFixedHeight(30);
    sourceBar->addWidget(startBtn);
    sourceBar->addWidget(deskBtn);
    sourceBar->addWidget(filterEdit, 1);
    root->addLayout(sourceBar);

    auto *sourceList = new QListWidget;
    sourceList->setObjectName("appSourceList");
    sourceList->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sourceList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sourceList->setSelectionMode(QAbstractItemView::SingleSelection);
    sourceList->setVerticalScrollMode(QAbstractItemView::ScrollPerItem);
    sourceList->setMouseTracking(true);
    sourceList->setFrameShape(QFrame::NoFrame);
    sourceList->setItemDelegate(new AppSourceDelegate(sourceList));
    const int rowH = AppSourceDelegate::rowHeight(sourceList->font());
    sourceList->setFixedHeight(rowH * 4 + 8);
    root->addWidget(sourceList);

    auto *pickedLabel = new QLabel(QString::fromUtf8(
        "可从上表挑选，也可手动填写名称和路径"));
    pickedLabel->setObjectName("dialogNote");
    pickedLabel->setFixedHeight(16);
    root->addWidget(pickedLabel);

    // 名称 + 别名同排；路径 + 浏览同排，输入框与按钮等高。
    auto *nameCol = new QVBoxLayout;
    nameCol->setSpacing(3);
    auto *nameLabel = new QLabel(QString::fromUtf8("名称（说话用）*"));
    nameLabel->setObjectName("muted");
    auto *nameEdit = new QLineEdit;
    nameEdit->setPlaceholderText(QString::fromUtf8("说话用，如 OpenSquilla"));
    nameEdit->setFixedHeight(32);
    nameCol->addWidget(nameLabel);
    nameCol->addWidget(nameEdit);

    auto *aliasCol = new QVBoxLayout;
    aliasCol->setSpacing(3);
    auto *aliasLabel =
        new QLabel(QString::fromUtf8("别名（可选，空格分隔）"));
    aliasLabel->setObjectName("muted");
    auto *aliasEdit = new QLineEdit;
    aliasEdit->setPlaceholderText(QString::fromUtf8("如 squilla 斯齐拉"));
    aliasEdit->setFixedHeight(32);
    aliasCol->addWidget(aliasLabel);
    aliasCol->addWidget(aliasEdit);

    auto *formRow = new QHBoxLayout;
    formRow->setSpacing(8);
    formRow->addLayout(nameCol, 1);
    formRow->addLayout(aliasCol, 1);
    root->addLayout(formRow);

    auto *pathLabel =
        new QLabel(QString::fromUtf8("路径（exe / .lnk / 网址）*"));
    pathLabel->setObjectName("muted");
    root->addWidget(pathLabel);
    auto *pathRow = new QHBoxLayout;
    pathRow->setSpacing(6);
    auto *pathEdit = new QLineEdit;
    pathEdit->setPlaceholderText(
        QString::fromUtf8("C:\\Program Files\\...\\app.exe"));
    pathEdit->setFixedHeight(32);
    auto *browse = new QPushButton(QString::fromUtf8("浏览…"));
    browse->setObjectName("ghostSmall");
    browse->setCursor(Qt::PointingHandCursor);
    browse->setFixedHeight(32);
    browse->setMinimumWidth(72);
    pathRow->addWidget(pathEdit, 1);
    pathRow->addWidget(browse);
    root->addLayout(pathRow);

    auto *errorLabel = new QLabel;
    errorLabel->setObjectName("dialogNote");
    errorLabel->setWordWrap(true);
    errorLabel->hide();
    root->addWidget(errorLabel);

    auto *foot = new QHBoxLayout;
    foot->setSpacing(8);
    auto *hint = new QLabel(QString::fromUtf8(
        "保存后说「打开 名称」即可启动"));
    hint->setObjectName("dialogNote");
    auto *cancel = new QPushButton(QString::fromUtf8("取消"));
    cancel->setObjectName("ghostSmall");
    cancel->setCursor(Qt::PointingHandCursor);
    cancel->setFixedHeight(34);
    auto *save = new QPushButton(QString::fromUtf8("保存"));
    save->setObjectName("primary");
    save->setCursor(Qt::PointingHandCursor);
    save->setFixedHeight(34);
    save->setFixedWidth(86);
    save->setEnabled(false);
    foot->addWidget(hint);
    foot->addStretch(1);
    foot->addWidget(cancel);
    foot->addWidget(save);
    root->addLayout(foot);

    // 两个来源都扫一遍；计数上页签，切换即时。
    QHash<QString, QVector<AppSourceItem>> sourceCache;
    sourceCache.insert(QStringLiteral("startmenu"),
                       AppLauncher::sourceItems(QStringLiteral("startmenu")));
    sourceCache.insert(QStringLiteral("desktop"),
                       AppLauncher::sourceItems(QStringLiteral("desktop")));
    QVector<AppSourceItem> currentItems;

    const auto clearError = [&] {
        errorLabel->clear();
        errorLabel->hide();
    };
    const auto updateSave = [&] {
        save->setEnabled(!nameEdit->text().trimmed().isEmpty() &&
                         !pathEdit->text().trimmed().isEmpty());
    };
    const auto refreshCounts = [&] {
        startBtn->setText(QString::fromUtf8("开始菜单 · %1")
                              .arg(sourceCache.value(QStringLiteral("startmenu"))
                                       .size()));
        deskBtn->setText(QString::fromUtf8("桌面 · %1")
                             .arg(sourceCache.value(QStringLiteral("desktop"))
                                      .size()));
    };
    const auto updatePicked = [&] {
        const QString path = pathEdit->text().trimmed();
        if (path.isEmpty()) {
            pickedLabel->setStyleSheet(QString());
            pickedLabel->setText(QString::fromUtf8(
                "可从上表挑选，也可手动填写名称和路径"));
            return;
        }
        for (const AppSourceItem &item : currentItems) {
            if (item.path.compare(path, Qt::CaseInsensitive) == 0) {
                pickedLabel->setStyleSheet(
                    QStringLiteral("color:%1;").arg(
                        ThemeManager::instance().css(QStringLiteral("accent"))));
                pickedLabel->setText(
                    QString::fromUtf8("✓ 已选：%1 · %2")
                        .arg(item.name, item.folder));
                return;
            }
        }
        pickedLabel->setStyleSheet(QString());
        pickedLabel->setText(
            QString::fromUtf8("手动填写路径（未从列表选择）"));
    };
    const auto syncSelection = [&] {
        const QString path = pathEdit->text().trimmed();
        QListWidgetItem *match = nullptr;
        for (int i = 0; i < sourceList->count(); ++i) {
            QListWidgetItem *row = sourceList->item(i);
            if (row != nullptr && !path.isEmpty() &&
                row->data(Qt::UserRole).toString().compare(
                    path, Qt::CaseInsensitive) == 0) {
                match = row;
                break;
            }
        }
        if (match != nullptr) {
            sourceList->setCurrentItem(match);
        } else {
            sourceList->clearSelection();
            sourceList->setCurrentItem(nullptr);
        }
        updatePicked();
    };
    const auto renderList = [&] {
        sourceList->clear();
        const QString q = filterEdit->text().trimmed();
        const QString path = pathEdit->text().trimmed();
        for (const AppSourceItem &item : currentItems) {
            if (!q.isEmpty() &&
                !item.name.contains(q, Qt::CaseInsensitive) &&
                !item.path.contains(q, Qt::CaseInsensitive) &&
                !item.folder.contains(q, Qt::CaseInsensitive)) {
                continue;
            }
            auto *row = new QListWidgetItem(item.name);
            row->setData(Qt::UserRole, item.path);
            row->setData(Qt::UserRole + 1, item.folder);
            row->setToolTip(item.path + QStringLiteral("\n") + item.folder);
            sourceList->addItem(row);
            if (!path.isEmpty() &&
                item.path.compare(path, Qt::CaseInsensitive) == 0) {
                sourceList->setCurrentItem(row);
            }
        }
        if (sourceList->count() == 0) {
            auto *empty = new QListWidgetItem(
                q.isEmpty() ? QString::fromUtf8(
                                  "这个位置没有找到应用或快捷方式")
                            : QString::fromUtf8("没有匹配的应用"));
            empty->setFlags(Qt::NoItemFlags);
            sourceList->addItem(empty);
        }
    };
    const auto fillSource = [&](const QString &kind) {
        startBtn->setChecked(kind == QStringLiteral("startmenu"));
        deskBtn->setChecked(kind == QStringLiteral("desktop"));
        currentItems = sourceCache.value(kind);
        renderList();
        updatePicked();
    };

    connect(startBtn, &QPushButton::clicked, &dialog,
            [fillSource] { fillSource(QStringLiteral("startmenu")); });
    connect(deskBtn, &QPushButton::clicked, &dialog,
            [fillSource] { fillSource(QStringLiteral("desktop")); });
    connect(filterEdit, &QLineEdit::textChanged, &dialog,
            [renderList](const QString &) { renderList(); });
    connect(sourceList, &QListWidget::itemClicked, &dialog,
            [&](QListWidgetItem *item) {
                if (item == nullptr ||
                    !(item->flags() & Qt::ItemIsEnabled)) {
                    return;
                }
                clearError();
                nameEdit->setText(item->text());
                pathEdit->setText(item->data(Qt::UserRole).toString());
                updateSave();
                syncSelection();
            });
    connect(nameEdit, &QLineEdit::textChanged, &dialog,
            [&](const QString &) {
                clearError();
                updateSave();
            });
    connect(pathEdit, &QLineEdit::textChanged, &dialog,
            [&](const QString &) {
                clearError();
                updateSave();
                syncSelection();
            });
    connect(browse, &QPushButton::clicked, this, [this, pathEdit, nameEdit] {
        const QString file = QFileDialog::getOpenFileName(
            this, QString::fromUtf8("选择应用"),
            QStandardPaths::writableLocation(QStandardPaths::HomeLocation),
            QString::fromUtf8(
                "程序/快捷方式 (*.exe *.lnk *.url *.bat *.cmd);;所有文件 (*.*)"));
        if (!file.isEmpty()) {
            pathEdit->setText(QDir::toNativeSeparators(file));
            if (nameEdit->text().trimmed().isEmpty()) {
                nameEdit->setText(QFileInfo(file).completeBaseName());
            }
        }
    });
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(save, &QPushButton::clicked, &dialog, [&] {
        const QString name = nameEdit->text().trimmed();
        const QString path = pathEdit->text().trimmed();
        if (name.isEmpty() || path.isEmpty()) {
            errorLabel->setStyleSheet(QStringLiteral("color:%1;").arg(
                ThemeManager::instance().css(QStringLiteral("danger"))));
            errorLabel->setText(QString::fromUtf8("名称和路径都要填。"));
            errorLabel->show();
            return;
        }
        QString error;
        const QStringList aliases =
            parseAliasList(QJsonValue(aliasEdit->text()));
        if (!addCustomEntry(name, path, aliases, &error)) {
            errorLabel->setStyleSheet(QStringLiteral("color:%1;").arg(
                ThemeManager::instance().css(QStringLiteral("danger"))));
            errorLabel->setText(error);
            errorLabel->show();
            return;
        }
        dialog.accept();
    });

    refreshCounts();
    fillSource(QStringLiteral("startmenu"));
    updateSave();
    dialog.exec();
}

void AppPage::removeCustomApp(const QString &name, const QString &path) {
    // 不用 QMessageBox：它的按钮没有样式规则，深色弹窗里原生按钮几乎看不清，
    // 也没法落「确认」文案。这里用添加应用同款的深色对话框。
    QDialog dialog(this);
    dialog.setObjectName("voiceDialog");
    dialog.setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    dialog.setModal(true);
    dialog.setFixedWidth(360);

    auto *root = new QVBoxLayout(&dialog);
    root->setContentsMargins(18, 16, 18, 16);
    root->setSpacing(12);

    auto *title = new QLabel(QString::fromUtf8("移除自定义应用"));
    title->setObjectName("captureTitle");
    root->addWidget(title);

    auto *text = new QLabel(QString::fromUtf8(
        "不再通过语音/按键打开「%1」？应用本身不会被卸载。").arg(name));
    text->setWordWrap(true);
    root->addWidget(text);

    auto *foot = new QHBoxLayout;
    auto *cancel = new QPushButton(QString::fromUtf8("取消"));
    cancel->setObjectName("ghostSmall");
    cancel->setCursor(Qt::PointingHandCursor);
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    auto *confirm = new QPushButton(QString::fromUtf8("确认移除"));
    confirm->setObjectName("primary");
    confirm->setCursor(Qt::PointingHandCursor);
    confirm->setFixedWidth(86);
    connect(confirm, &QPushButton::clicked, &dialog, &QDialog::accept);
    foot->addStretch(1);
    foot->addWidget(cancel);
    foot->addWidget(confirm);
    root->addLayout(foot);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    QJsonArray apps;
    for (const QJsonValue &value : store_->uiArray(QStringLiteral("custom_apps"))) {
        const QJsonObject obj = value.toObject();
        if (obj.value("name").toString() == name &&
            obj.value("path").toString() == path) {
            continue;
        }
        apps.append(value);
    }
    persistCustomApps(apps);
}

void AppPage::hideBuiltinApp(const QString &id, const QString &name) {
    // 和移除自定义应用同款深色确认框。
    QDialog dialog(this);
    dialog.setObjectName("voiceDialog");
    dialog.setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    dialog.setModal(true);
    dialog.setFixedWidth(380);

    auto *root = new QVBoxLayout(&dialog);
    root->setContentsMargins(18, 16, 18, 16);
    root->setSpacing(12);

    auto *title = new QLabel(QString::fromUtf8("隐藏内置应用"));
    title->setObjectName("captureTitle");
    root->addWidget(title);

    auto *text = new QLabel(QString::fromUtf8(
        "从应用页隐藏「%1」？应用本身不会被卸载，随时可以点「恢复默认」找回。")
                                .arg(name));
    text->setWordWrap(true);
    root->addWidget(text);

    auto *foot = new QHBoxLayout;
    auto *cancel = new QPushButton(QString::fromUtf8("取消"));
    cancel->setObjectName("ghostSmall");
    cancel->setCursor(Qt::PointingHandCursor);
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    auto *confirm = new QPushButton(QString::fromUtf8("确认隐藏"));
    confirm->setObjectName("primary");
    confirm->setCursor(Qt::PointingHandCursor);
    confirm->setFixedWidth(86);
    connect(confirm, &QPushButton::clicked, &dialog, &QDialog::accept);
    foot->addStretch(1);
    foot->addWidget(cancel);
    foot->addWidget(confirm);
    root->addLayout(foot);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    QStringList hidden = AppLauncher::hiddenApps();
    if (!hidden.contains(id)) {
        hidden << id;
    }
    persistHiddenApps(hidden);
}

void AppPage::restoreHidden() {
    if (AppLauncher::hiddenApps().isEmpty()) {
        return;
    }
    persistHiddenApps({});
}

// 手机页的应用图标：按 128px 现取现转 PNG，缓存到下次 rebuild（换主题/改目录
// 会清空并让 webIconRev 递增，URL 跟着变，浏览器缓存自然失效）。
QByteArray AppPage::webIconPng(const QString &id) {
    const auto cached = webIconCache_.constFind(id);
    if (cached != webIconCache_.constEnd()) {
        return cached.value();
    }
    const QIcon icon = iconSources_.value(id);
    if (icon.isNull()) {
        return {};
    }
    const QPixmap pm = icon.pixmap(kWebIconPx, kWebIconPx);
    if (pm.isNull()) {
        return {};
    }
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (!pm.save(&buffer, "PNG")) {
        return {};
    }
    webIconCache_.insert(id, png);
    return png;
}

QJsonObject AppPage::webState() {
    int installed = 0;
    QJsonArray rows;
    const QVector<AppEntry> &catalog = AppLauncher::appPageCatalog();
    for (const AppEntry &entry : catalog) {
        const AppTarget target = AppLauncher::resolve(entry);
        if (target.found) {
            ++installed;
        }
        rows.append(QJsonObject{
            {QStringLiteral("id"), entry.id},
            {QStringLiteral("name"), entry.name},
            {QStringLiteral("icon"), iconUrls_.value(entry.id)},
            {QStringLiteral("state"), appStateShort(entry, target)},
            {QStringLiteral("stateTip"), appStateTip(entry, target)},
            {QStringLiteral("found"), target.found},
            {QStringLiteral("custom"),
             entry.id.startsWith(QStringLiteral("custom:"))},
            {QStringLiteral("customPath"), entry.customPath},
        });
    }
    QJsonArray hiddenList;
    for (const QString &appId : AppLauncher::hiddenApps()) {
        const AppEntry *entry = AppLauncher::findApp(appId);
        hiddenList.append(QJsonObject{
            {QStringLiteral("id"), appId},
            {QStringLiteral("name"),
             entry != nullptr ? entry->name : appId},
        });
    }
    return QJsonObject{
        {QStringLiteral("rows"), rows},
        {QStringLiteral("summary"), appSummaryText(installed, catalog.size())},
        {QStringLiteral("summaryTip"),
         appSummaryTip(installed, catalog.size())},
        {QStringLiteral("hiddenApps"), hiddenList},
        {QStringLiteral("hiddenCount"), hiddenList.size()},
        {QStringLiteral("voiceLaunch"),
         store_->uiBool(QStringLiteral("voice_launch"), true)},
        {QStringLiteral("systemControl"),
         store_->uiBool(SystemControlSettings::masterKey(), true)},
    };
}

void AppPage::webLaunch(const QString &id) {
    QString name = id;
    for (const AppEntry &entry : AppLauncher::catalog()) {
        if (entry.id == id) {
            name = entry.name;
            break;
        }
    }
    QString error;
    const bool ok = AppLauncher::launch(id, &error);
    emit launched(name, ok, error);
}

QJsonObject AppPage::webAddApp(const QString &name, const QString &path,
                               const QJsonValue &aliases) {
    QString error;
    if (!addCustomEntry(name, path, parseAliasList(aliases), &error)) {
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("code"), 400},
                           {QStringLiteral("cmd"), QStringLiteral("appAdd")},
                           {QStringLiteral("error"), error}};
    }
    return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("code"), 200},
        {QStringLiteral("cmd"), QStringLiteral("appAdd")},
        {QStringLiteral("name"), name.trimmed()},
    };
}

QJsonObject AppPage::webRemoveApp(const QString &rawName,
                                  const QString &rawPath) {
    const QString name = rawName.trimmed();
    const QString path = rawPath.trimmed();
    if (name.isEmpty() && path.isEmpty()) {
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("code"), 400},
                           {QStringLiteral("cmd"), QStringLiteral("appRemove")},
                           {QStringLiteral("error"),
                            QString::fromUtf8("缺少要移除的应用名称或路径")}};
    }
    QJsonArray apps;
    bool removed = false;
    QString removedName = name;
    for (const QJsonValue &value :
         store_->uiArray(QStringLiteral("custom_apps"))) {
        const QJsonObject obj = value.toObject();
        const bool matchName =
            name.isEmpty() || obj.value(QStringLiteral("name")).toString() == name;
        const bool matchPath =
            path.isEmpty() || obj.value(QStringLiteral("path")).toString() == path;
        if (matchName && matchPath) {
            removed = true;
            removedName = obj.value(QStringLiteral("name")).toString();
            continue;
        }
        apps.append(value);
    }
    if (!removed) {
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("code"), 400},
                           {QStringLiteral("cmd"), QStringLiteral("appRemove")},
                           {QStringLiteral("error"),
                            QString::fromUtf8("没有找到这个自定义应用")}};
    }
    persistCustomApps(apps);
    return QJsonObject{{QStringLiteral("ok"), true},
                       {QStringLiteral("code"), 200},
                       {QStringLiteral("cmd"), QStringLiteral("appRemove")},
                       {QStringLiteral("name"), removedName}};
}

QJsonObject AppPage::webHideApp(const QString &id) {
    const AppEntry *entry = AppLauncher::findApp(id);
    if (entry == nullptr) {
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("code"), 400},
                           {QStringLiteral("cmd"), QStringLiteral("appHide")},
                           {QStringLiteral("error"),
                            QString::fromUtf8("不认识的应用")}};
    }
    if (!entry->customPath.isEmpty()) {
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("code"), 400},
                           {QStringLiteral("cmd"), QStringLiteral("appHide")},
                           {QStringLiteral("error"),
                            QString::fromUtf8("自定义应用请直接移除")}};
    }
    QStringList hidden = AppLauncher::hiddenApps();
    if (!hidden.contains(id)) {
        hidden << id;
        persistHiddenApps(hidden);
    }
    return QJsonObject{{QStringLiteral("ok"), true},
                       {QStringLiteral("code"), 200},
                       {QStringLiteral("cmd"), QStringLiteral("appHide")},
                       {QStringLiteral("id"), id},
                       {QStringLiteral("name"), entry->name}};
}

QJsonObject AppPage::webRestoreHidden(const QString &id) {
    const QString target = id.trimmed();
    QStringList hidden = AppLauncher::hiddenApps();
    if (hidden.isEmpty()) {
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("code"), 200},
                           {QStringLiteral("cmd"), QStringLiteral("appRestore")},
                           {QStringLiteral("restored"), 0}};
    }
    QStringList remain;
    int restored = 0;
    for (const QString &appId : hidden) {
        if (target.isEmpty() || appId == target) {
            ++restored;
            continue;
        }
        remain << appId;
    }
    if (restored > 0) {
        persistHiddenApps(remain);
    }
    return QJsonObject{{QStringLiteral("ok"), true},
                       {QStringLiteral("code"), 200},
                       {QStringLiteral("cmd"), QStringLiteral("appRestore")},
                       {QStringLiteral("restored"), restored}};
}

QJsonObject AppPage::webRescan() {
    AppLauncher::refreshCache();
    rebuild();
    emit changed();
    return QJsonObject{{QStringLiteral("ok"), true},
                       {QStringLiteral("code"), 200},
                       {QStringLiteral("cmd"), QStringLiteral("appRescan")}};
}

QJsonObject AppPage::webSources(const QString &rawSource) {
    const QString source = rawSource.trimmed().toLower();
    const QString label = sourceLabel(source);
    if (label.isEmpty()) {
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("code"), 400},
                           {QStringLiteral("cmd"), QStringLiteral("appSources")},
                           {QStringLiteral("source"), source},
                           {QStringLiteral("error"),
                            QString::fromUtf8("不支持的来源目录")}};
    }
    QJsonArray items;
    for (const AppSourceItem &item : AppLauncher::sourceItems(source)) {
        items.append(QJsonObject{{QStringLiteral("name"), item.name},
                                 {QStringLiteral("path"), item.path},
                                 {QStringLiteral("folder"), item.folder}});
    }
    return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("code"), 200},
        {QStringLiteral("cmd"), QStringLiteral("appSources")},
        {QStringLiteral("source"), source},
        {QStringLiteral("label"), label},
        {QStringLiteral("items"), items},
    };
}

QJsonObject AppPage::webPickFile() {
    const QString file = QFileDialog::getOpenFileName(
        this, QString::fromUtf8("选择应用"),
        QStandardPaths::writableLocation(QStandardPaths::HomeLocation),
        QString::fromUtf8(
            "程序/快捷方式 (*.exe *.lnk *.url *.bat *.cmd);;所有文件 (*.*)"));
    if (file.isEmpty()) {
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("code"), 200},
                           {QStringLiteral("cmd"), QStringLiteral("appPickFile")},
                           {QStringLiteral("cancelled"), true}};
    }
    return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("code"), 200},
        {QStringLiteral("cmd"), QStringLiteral("appPickFile")},
        {QStringLiteral("path"), file},
        {QStringLiteral("name"), QFileInfo(file).completeBaseName()},
    };
}

void AppPage::webSetVoiceLaunch(bool on) {
    store_->setUiBool(QStringLiteral("voice_launch"), on);
    if (voiceSwitch_ != nullptr) {
        voiceSwitch_->setChecked(on);
    }
}

void AppPage::webSetSystemControl(bool on) {
    store_->setUiBool(SystemControlSettings::masterKey(), on);
    if (systemSwitch_ != nullptr) {
        systemSwitch_->setChecked(on);
    }
}
