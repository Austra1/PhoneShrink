#include "ui/gallery.h"
#include "device/protocol.h"
#include "ui/appearance/art.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/catalog_model.h"
#include "ui/dialogs.h"
#include <QButtonGroup>
#include <QComboBox>
#include <QEvent>
#include <QFontMetrics>
#include <QFontMetricsF>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLayout>
#include <QLineEdit>
#include <QListView>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QStackedLayout>
#include <QStyledItemDelegate>
#include <QTextDocument>
#include <algorithm>
#include <cmath>
#include <utility>

using namespace Qt::StringLiterals;
namespace phoneshrink {
void ElidedLabel::setFullText(const QString &t) { full = t; setToolTip(Qt::convertFromPlainText(t)); setAccessibleName(t); fit(); }
void ElidedLabel::resizeEvent(QResizeEvent *e) { QLabel::resizeEvent(e); fit(); }
void ElidedLabel::fit() { setText(fontMetrics().elidedText(full, Qt::ElideMiddle, contentsRect().width())); }

namespace {
using appearance::Glyph;
using appearance::Illustration;
using appearance::Status;
using appearance::Type;
using appearance::Button;
namespace space = appearance::space;
namespace metric = appearance::metric;
enum FolderRole { Raw = Qt::UserRole, Relative, Count, Total };
constexpr int kFolderHeight = 122, kVideoHeight = 186, kSearchDebounceMs = 120;

struct CardMetrics { int sectionH, bodyH, detailH, folderH, videoH; };
CardMetrics cardMetrics(const QFont &base) {
    const int s = qMax(22, QFontMetrics(appearance::font(Type::Section, base)).height() + 2);
    const int b = qMax(21, QFontMetrics(appearance::font(Type::Body, base)).height() + 2);
    const int d = qMax(17, QFontMetrics(appearance::font(Type::Detail, base)).height() + 2);
    return {s, b, d, kFolderHeight + (s - 22) + 2 * (d - 17), kVideoHeight + (b - 21) + 2 * (d - 17)};
}

QString relativeFolder(const QByteArray &parent, const BoundRoot &root) {
    const auto vol = root.primary ? QString{} : displayPath(root.path.mid(root.path.lastIndexOf('/') + 1));
    if (parent == root.path) return root.primary ? u"存储根目录"_s : vol;
    const auto path = displayIdentity(displayPath(parent.mid(root.path.size() + 1)));
    return vol.isEmpty() ? path : vol + u'/' + path;
}

class FilterBarContainer final : public QWidget {
public:
    explicit FilterBarContainer(QWidget *parent = nullptr) : QWidget(parent) {
        setAttribute(Qt::WA_StyledBackground, false);
    }
protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = appearance::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(t.highContrast ? palette().color(QPalette::Mid) : t.cardHairline, 1.0));
        p.setBrush(t.highContrast ? palette().color(QPalette::Window) : t.sidebarBg);
        p.drawRoundedRect(r, metric::mediaRadius, metric::mediaRadius);
    }
};

class CaptionPillLabel final : public QLabel {
public:
    explicit CaptionPillLabel(QWidget *parent = nullptr) : QLabel(parent) {
        setTextFormat(Qt::PlainText);
        setAlignment(Qt::AlignCenter);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        appearance::setType(*this, Type::Detail);
        appearance::setTabularNumbers(*this);
        setContentsMargins(9, 2, 9, 2);
    }
    QSize sizeHint() const override {
        if (text().isEmpty()) return QSize(0, 22);
        const QFontMetrics fm(font());
        return QSize(fm.horizontalAdvance(text()) + 18, qMax(22, fm.height() + 6));
    }
protected:
    void paintEvent(QPaintEvent *) override {
        if (text().isEmpty()) return;
        const auto &t = appearance::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        const qreal rad = r.height() * 0.5;
        p.setPen(QPen(t.highContrast ? palette().color(QPalette::Mid) : t.cardHairline, 1.0));
        p.setBrush(t.highContrast ? palette().color(QPalette::Window) : t.wellBg);
        p.drawRoundedRect(r, rad, rad);
        p.setFont(font());
        p.setPen(t.highContrast ? palette().color(QPalette::WindowText) : t.textSecondary);
        p.drawText(r, Qt::AlignCenter, text());
    }
};

class WarningIconWidget final : public QWidget {
public:
    explicit WarningIconWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setFixedSize(14, 14);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const auto st = appearance::statusColors(Status::Warning);
        appearance::paintGlyph(p, QRectF(0.5, 0.5, 13.0, 13.0), Glyph::Warning, st.ink);
    }
};

class EmptyStateArt final : public QWidget {
public:
    explicit EmptyStateArt(QWidget *parent = nullptr) : QWidget(parent) {
        setFixedSize(64, 64);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }
    void setKind(Illustration next) {
        if (kind == next) return;
        kind = next;
        update();
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        appearance::paintIllustration(p, QRectF(rect()).adjusted(2, 2, -2, -2), kind);
    }
private:
    Illustration kind = Illustration::EmptyFolder;
};

class FilterFlowLayout final : public QLayout {
public:
    explicit FilterFlowLayout(QWidget *parent = nullptr, int spacing = space::small) : QLayout(parent), gap(spacing) {
        setContentsMargins(10, 6, 10, 6);
    }
    ~FilterFlowLayout() override {
        while (auto *it = takeAt(0)) delete it;
    }
    void addItem(QLayoutItem *item) override { items.append(item); }
    int count() const override { return items.size(); }
    QLayoutItem *itemAt(int index) const override { return items.value(index); }
    QLayoutItem *takeAt(int index) override { return index >= 0 && index < items.size() ? items.takeAt(index) : nullptr; }
    Qt::Orientations expandingDirections() const override { return {}; }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override { return doLayout({0, 0, width, 0}, true); }
    void setGeometry(const QRect &rect) override { QLayout::setGeometry(rect); doLayout(rect, false); }
    QSize sizeHint() const override { return minimumSize(); }
    QSize minimumSize() const override {
        QSize sz;
        for (const auto *it : items) {
            if (it->widget() && it->widget()->isHidden()) continue;
            sz = sz.expandedTo(it->minimumSize());
        }
        const auto m = contentsMargins();
        return sz + QSize(m.left() + m.right(), m.top() + m.bottom());
    }
private:
    int doLayout(const QRect &rect, bool dryRun) const {
        const auto m = contentsMargins();
        const QRect eff = rect.adjusted(m.left(), m.top(), -m.right(), -m.bottom());
        int x = eff.x(), y = eff.y(), lineH = 0;
        for (auto *it : items) {
            if (it->widget() && it->widget()->isHidden()) continue;
            const QSize hint = it->sizeHint();
            int nextX = x + hint.width() + gap;
            if (nextX - gap > eff.right() + 1 && lineH > 0) {
                x = eff.x();
                y += lineH + gap;
                nextX = x + hint.width() + gap;
                lineH = 0;
            }
            if (!dryRun) it->setGeometry({QPoint(x, y), hint});
            x = nextX;
            lineH = qMax(lineH, hint.height());
        }
        return y + lineH - rect.y() + m.bottom();
    }
    QList<QLayoutItem *> items;
    int gap;
};

class CardGrid final : public QListView {
public:
    CardGrid(int targetWidth, bool videoCard) : targetWidth(targetWidth), videoCard(videoCard) {}
    int cardHeight() const { const auto m = cardMetrics(font()); return videoCard ? m.videoH : m.folderH; }
protected:
    void keyPressEvent(QKeyEvent *e) override {
        if (selectionMode() == MultiSelection && e->key() == Qt::Key_Space && e->modifiers() == Qt::NoModifier && currentIndex().isValid()) {
            if (!e->isAutoRepeat()) selectionModel()->select(currentIndex(), QItemSelectionModel::Toggle);
            e->accept(); return;
        }
        QListView::keyPressEvent(e);
    }
    void resizeEvent(QResizeEvent *e) override { syncGrid(false); QListView::resizeEvent(e); }
    void changeEvent(QEvent *e) override {
        QListView::changeEvent(e);
        if (e->type() == QEvent::FontChange || e->type() == QEvent::ApplicationFontChange || e->type() == QEvent::StyleChange) syncGrid(true);
    }
private:
    void syncGrid(bool relayout) {
        const auto avail = width() - 2 * frameWidth() - 2 - style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, this);
        const auto cell = QSize(avail > 0 ? avail / qMax(1, avail / targetWidth) : targetWidth, cardHeight());
        if (cell != gridSize()) { setGridSize(cell); if (relayout) doItemsLayout(); }
    }
    int targetWidth; bool videoCard;
};

QListView *makeGrid(const char *name, int targetWidth, bool videoCard) {
    auto *v = new CardGrid(targetWidth, videoCard);
    v->setObjectName(name); v->setViewMode(QListView::IconMode); v->setMovement(QListView::Static);
    v->setResizeMode(QListView::Adjust); v->setUniformItemSizes(true); v->setGridSize({targetWidth, v->cardHeight()});
    if (videoCard) { v->setLayoutMode(QListView::Batched); v->setBatchSize(512); }
    v->setMouseTracking(true); v->setFrameShape(QFrame::NoFrame);
    v->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel); v->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    v->setSelectionRectVisible(false); v->setEditTriggers(QAbstractItemView::NoEditTriggers);
    return v;
}

void paintText(QPainter &p, const QRect &r, const QString &val, const QColor &ink, Type type = Type::Detail,
               Qt::TextElideMode elide = Qt::ElideRight, int align = Qt::AlignLeft, bool tabular = false, bool bold = false) {
    const auto before = p.font();
    QFont f = appearance::font(type, before);
    if (tabular) f.setFeature(QFont::Tag("tnum"), 1);
    if (bold) f.setWeight(QFont::DemiBold);
    p.setFont(f); p.setPen(ink);
    p.drawText(r, align | Qt::AlignVCenter | Qt::TextSingleLine | Qt::TextForceLeftToRight, p.fontMetrics().elidedText(val, elide, r.width()));
    p.setFont(before);
}

void paintFrostedPill(QPainter &p, const QRectF &r, const QString &text, const QColor &dotColor, bool highContrast) {
    const auto &t = appearance::tokens();
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    const qreal rad = r.height() * 0.5;
    if (highContrast) {
        p.setPen(QPen(t.mediaText, 1.0));
        p.setBrush(t.mediaStageBg);
    } else {
        p.setPen(QPen(QColor(255, 255, 255, 38), 1.0));
        p.setBrush(QColor(16, 18, 22, 174));
    }
    p.drawRoundedRect(r, rad, rad);

    QFont f = appearance::font(Type::Caption, p.font());
    f.setFeature(QFont::Tag("tnum"), 1);
    p.setFont(f);
    p.setPen(t.mediaText);
    if (dotColor.isValid()) {
        p.setPen(Qt::NoPen);
        p.setBrush(dotColor);
        p.drawEllipse(QPointF(r.left() + 8.5, r.center().y()), 2.6, 2.6);
        p.setPen(t.mediaText);
        const qreal textLeft = r.left() + 14.5;
        p.drawText(QRectF(textLeft, r.top(), r.right() - textLeft - 7.0, r.height()),
                   Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine, text);
    } else {
        p.drawText(r, Qt::AlignCenter | Qt::TextSingleLine, text);
    }
    p.restore();
}

class CardDelegate final : public QStyledItemDelegate {
public:
    CardDelegate(const Gallery &owner, QListView *view, const CatalogModel *model = nullptr,
                 const std::function<ThumbnailState(const CatalogRow &)> *lookup = nullptr)
        : QStyledItemDelegate(view), owner(owner), view(view), catalog(model), thumbnailLookup(lookup) {}
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override { return view->gridSize(); }
    void paint(QPainter *p, const QStyleOptionViewItem &opt, const QModelIndex &i) const override {
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        p->setRenderHint(QPainter::SmoothPixmapTransform, true);
        p->setFont(opt.font);

        const bool marked = opt.state.testFlag(QStyle::State_Selected);
        const bool hover = opt.state.testFlag(QStyle::State_MouseOver);
        const bool focus = opt.state.testFlag(QStyle::State_HasFocus);
        const bool hc = appearance::usesSystemPalette();
        const auto &t = appearance::tokens();
        const auto card = opt.rect.adjusted(3, 3, -4, -4);
        const QColor titleInk = marked ? t.selectionText : t.textPrimary;
        const QColor mutedInk = marked ? t.selectionText : t.textSecondary;
        const QColor faintInk = marked ? t.selectionText : t.textTertiary;
        const bool still = owner.mediaKind() == MediaKind::Image;

        // Card backdrop & focus ring
        if (marked || hover || focus) {
            const bool inset = marked && focus && hc;
            if (marked) {
                p->setPen(Qt::NoPen);
                p->setBrush(t.selectionBg);
                p->drawRoundedRect(card, metric::cardRadius, metric::cardRadius);
            } else if (hover) {
                p->setPen(hc ? QPen(t.hairline, 1.0) : QPen(t.cardHairline, 1.0));
                p->setBrush(t.hoverBg);
                p->drawRoundedRect(QRectF(card).adjusted(0.5, 0.5, -0.5, -0.5), metric::cardRadius, metric::cardRadius);
            }
            if (focus) {
                if (inset) {
                    p->setPen(QPen(t.selectionText, metric::focus));
                    p->setBrush(Qt::NoBrush);
                    p->drawRoundedRect(card.adjusted(3, 3, -3, -3), metric::radius, metric::radius);
                } else {
                    if (!hc && t.focusHalo.alpha() > 0) {
                        p->setPen(QPen(t.focusHalo, 3.0));
                        p->setBrush(Qt::NoBrush);
                        p->drawRoundedRect(QRectF(card).adjusted(1.5, 1.5, -1.5, -1.5), metric::cardRadius, metric::cardRadius);
                    }
                    p->setPen(QPen(t.focusRing, 1.6));
                    p->setBrush(Qt::NoBrush);
                    p->drawRoundedRect(QRectF(card).adjusted(0.8, 0.8, -0.8, -0.8), metric::cardRadius, metric::cardRadius);
                }
            }
        }

        const auto m = cardMetrics(opt.font);
        const int left = card.left() + 8, width = card.width() - 16;

        if (catalog) {
            const auto &e = catalog->entry(catalog->idAt(i.row()));
            const QRect pic(left, card.top() + 8, width, 108);
            const QRectF picF(pic);

            // Dark cinema media frame
            p->setPen(Qt::NoPen);
            p->setBrush(t.mediaStageBg);
            p->drawRoundedRect(picF, metric::mediaRadius, metric::mediaRadius);

            const auto thumb = thumbnailLookup && *thumbnailLookup ? (*thumbnailLookup)(e) : ThumbnailState{};
            if (thumb.image.isNull()) {
                const QPointF center = picF.center() - QPointF(0, thumb.failed ? 9.0 : 0.0);
                if (!hc) {
                    p->setPen(QPen(QColor(255, 255, 255, 28), 1.0));
                    p->setBrush(QColor(255, 255, 255, 18));
                    p->drawEllipse(center, 18.0, 18.0);
                }
                appearance::paintGlyph(*p, QRectF(center.x() - 10.0, center.y() - 10.0, 20.0, 20.0),
                           still ? Glyph::Image : Glyph::Play, t.mediaText);
                if (thumb.failed) {
                    paintText(*p, {pic.left() + 6, int(center.y()) + 20, pic.width() - 12, 18},
                              u"无预览图"_s, t.mediaText, Type::Caption, Qt::ElideRight, Qt::AlignHCenter);
                }
            } else {
                QPainterPath mask;
                mask.addRoundedRect(picF, metric::mediaRadius, metric::mediaRadius);
                p->save();
                p->setClipPath(mask);
                QRect photo(QPoint{}, thumb.image.size().scaled(pic.size(), Qt::KeepAspectRatio));
                photo.moveCenter(pic.center());
                p->drawImage(photo, thumb.image);
                p->restore();
            }

            // Crisp subtle inner rim on media frame
            p->setPen(QPen(hc ? t.hairline : QColor(255, 255, 255, 22), 1.0));
            p->setBrush(Qt::NoBrush);
            p->drawRoundedRect(picF.adjusted(0.5, 0.5, -0.5, -0.5), metric::mediaRadius, metric::mediaRadius);

            // Accent blue selection ring around media frame
            if (marked) {
                p->setPen(QPen(hc ? t.selectionText : t.accent, 2.5));
                p->setBrush(Qt::NoBrush);
                p->drawRoundedRect(picF.adjusted(-0.8, -0.8, 0.8, 0.8), metric::mediaRadius + 0.8, metric::mediaRadius + 0.8);
            }

            // Top-left circular blue selection badge
            if (marked || hover || focus) {
                const QRectF chk(picF.left() + 7.0, picF.top() + 7.0, 22.0, 22.0);
                if (marked) {
                    p->setPen(QPen(hc ? t.onAccent : QColor(255, 255, 255, 235), 1.5));
                    p->setBrush(t.accent);
                    p->drawEllipse(chk);
                    appearance::paintGlyph(*p, chk.adjusted(4.0, 4.0, -4.0, -4.0), Glyph::Check, t.onAccent);
                } else {
                    p->setPen(QPen(QColor(255, 255, 255, 215), 1.4));
                    p->setBrush(QColor(16, 18, 22, 138));
                    p->drawEllipse(chk);
                }
            }

            // Top-right processed checkmark / status pill badge
            if (e.processed == Processed::Saved || e.processed == Processed::Replaced) {
                const QString procText = e.processed == Processed::Saved ? u"已另存"_s : u"已替换"_s;
                const QColor dotCol = e.processed == Processed::Saved ? QColor("#34D399") : QColor("#60A5FA");
                QFont capF = appearance::font(Type::Caption, opt.font);
                const qreal tw = std::ceil(QFontMetricsF(capF, p->device()).horizontalAdvance(procText));
                const qreal pw = qMin<qreal>(picF.width() - 42.0, tw + 24.0);
                if (pw >= 34.0) {
                    const QRectF badgeR(picF.right() - pw - 6.0, picF.top() + 6.0, pw, 20.0);
                    paintFrostedPill(*p, badgeR, procText, dotCol, hc);
                }
            }

            // Bottom-right frosted duration (video) or format (image) badge
            QString cornerBadge;
            if (!still) {
                if (e.media && e.media->seconds.state == FieldState::Known) {
                    cornerBadge = mediaCell(e.media.get(), CatalogModel::Duration);
                }
            } else {
                if (e.media && e.media->codec.state == FieldState::Known) {
                    cornerBadge = mediaCell(e.media.get(), CatalogModel::Codec);
                } else {
                    cornerBadge = imageNameFormat(e.mediaName());
                }
            }
            if (!cornerBadge.isEmpty()) {
                QFont capF = appearance::font(Type::Caption, opt.font);
                capF.setFeature(QFont::Tag("tnum"), 1);
                const qreal tw = std::ceil(QFontMetricsF(capF, p->device()).horizontalAdvance(cornerBadge));
                const qreal pw = qMin<qreal>(picF.width() - 14.0, tw + 18.0);
                if (pw >= 24.0) {
                    const QRectF durR(picF.right() - pw - 6.0, picF.bottom() - 25.0, pw, 19.0);
                    paintFrostedPill(*p, durR, cornerBadge, QColor{}, hc);
                }
            }

            // Crisp tabular metadata line below thumbnail
            QString meta = sizeLabel(e.bytes());
            if (e.media && e.media->dimensions.state == FieldState::Known) {
                meta += u" · "_s + mediaCell(e.media.get(), CatalogModel::Dimensions);
            }
            if (hc && e.processed == Processed::Saved) meta += u" · 已另存"_s;
            else if (hc && e.processed == Processed::Replaced) meta += u" · 已替换"_s;

            const int yTitle = pic.bottom() + 5;
            const int yMeta = yTitle + m.bodyH - 1;
            paintText(*p, {left, yTitle, width, m.bodyH}, displayIdentity(e.title), titleInk, Type::Body, Qt::ElideMiddle, Qt::AlignLeft, false, marked);
            paintText(*p, {left, yMeta, width, m.detailH}, meta, mutedInk, Type::Detail, Qt::ElideRight, Qt::AlignLeft, true);
            if (owner.page() == Gallery::Page::SearchVideos) {
                paintText(*p, {left, yMeta + m.detailH, width, m.detailH},
                          e.libraryPath.contains(u'/') ? e.libraryPath.section(u'/', 0, -2) : u"存储根目录"_s,
                          faintInk, Type::Detail, Qt::ElideMiddle);
            }
        } else {
            // Layered cobalt gradient folder card (Doc 03 §3)
            const QRectF folderArtRect(left, card.top() + 9, 46, 38);
            appearance::paintFolderIcon(*p, folderArtRect);

            const auto rel = i.data(Relative).toString();
            const bool nested = rel.contains(u'/');
            const int yTitle = card.top() + 52;
            const int ySub = yTitle + m.sectionH;
            paintText(*p, {left, yTitle, width, m.sectionH}, rel.section(u'/', -1), titleInk, Type::Section, Qt::ElideMiddle);
            if (nested) {
                paintText(*p, {left, ySub, width, m.detailH}, rel, faintInk, Type::Detail, Qt::ElideMiddle);
            }
            const QString stats = u"%1 个%2 · %3"_s
                .arg(i.data(Count).toLongLong())
                .arg(mediaLabel(owner.mediaKind()), sizeLabel(i.data(Total).toULongLong()));
            paintText(*p, {left, nested ? ySub + m.detailH + 1 : ySub + 1, width, m.detailH},
                      stats, mutedInk, Type::Detail, Qt::ElideRight, Qt::AlignLeft, true);
        }
        p->restore();
    }
private:
    const Gallery &owner; QListView *view; const CatalogModel *catalog;
    const std::function<ThumbnailState(const CatalogRow &)> *thumbnailLookup;
};
} // namespace

class FolderCards final : public QAbstractListModel {
public:
    using QAbstractListModel::QAbstractListModel;
    MediaKind kind = MediaKind::Video;
    int rowCount(const QModelIndex &p = {}) const override { return p.isValid() ? 0 : rows.size(); }
    QVariant data(const QModelIndex &i, int role) const override {
        if (!i.isValid()) return {};
        const auto &row = rows[i.row()];
        switch (role) {
        case Relative: case Qt::DisplayRole: return row.relative;
        case Raw: return row.group.parent;
        case Count: return row.group.items;
        case Total: return row.group.bytes;
        case Qt::ToolTipRole: return Qt::convertFromPlainText(
            (row.group.label.isEmpty() ? displayIdentity(displayPath(row.group.parent)) : row.relative) +
            u"\n%1 个%2 · %3"_s.arg(row.group.items).arg(mediaLabel(kind), sizeLabel(row.group.bytes)));
        default: return {};
        }
    }
    void reset() { beginResetModel(); byPath.clear(); rows.clear(); endResetModel(); }
    QString title(const QByteArray &path) const { const auto r = byPath.constFind(path); return r != byPath.cend() ? rows[*r].relative : QString{}; }
    void upsert(const BoundRoot &root, const QVector<DirectoryGroup> &batch) {
        QVector<Folder> added;
        for (const auto &g : batch) {
            const auto it = byPath.constFind(g.parent);
            if (!g.items) {
                if (it == byPath.cend()) continue;
                const int n = *it; beginRemoveRows({}, n, n); byPath.remove(g.parent); rows.removeAt(n);
                for (int i = n; i < rows.size(); ++i) byPath[rows[i].group.parent] = i;
                endRemoveRows(); continue;
            }
            if (it == byPath.cend()) added.append({g, g.label.isEmpty() ? relativeFolder(g.parent, root) : g.label});
            else { rows[*it].group = g; emit dataChanged(index(*it), index(*it)); }
        }
        if (added.isEmpty()) return;
        beginInsertRows({}, rows.size(), rows.size() + added.size() - 1);
        for (auto &row : added) { byPath.insert(row.group.parent, rows.size()); rows << std::move(row); }
        endInsertRows();
    }
private:
    struct Folder { DirectoryGroup group; QString relative; };
    QVector<Folder> rows; QHash<QByteArray, int> byPath;
};

class FolderOrder final : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;
    void search(QString value) { if (value != query) { beginFilterChange(); query = std::move(value); endFilterChange(Direction::Rows); } }
    void order(int sort) { metric = sort; invalidate(); }
protected:
    bool filterAcceptsRow(int row, const QModelIndex &p) const override {
        return query.isEmpty() || sourceModel()->index(row, 0, p).data(Relative).toString().contains(query, Qt::CaseInsensitive);
    }
    bool lessThan(const QModelIndex &a, const QModelIndex &b) const override {
        if (metric != 2) {
            const auto r = metric == 0 ? Total : Count;
            if (const auto x = a.data(r).toULongLong(), y = b.data(r).toULongLong(); x != y) return x > y;
        }
        const auto cmp = a.data(Relative).toString().compare(b.data(Relative).toString(), Qt::CaseInsensitive);
        return cmp ? cmp < 0 : a.data(Raw).toByteArray() < b.data(Raw).toByteArray();
    }
private:
    QString query; int metric = 0;
};

Gallery::Gallery(CatalogModel &model, QWidget *parent) : QWidget(parent), catalog(model) {
    setObjectName("gallery");
    auto *layout = makeBlock(this, space::small, 0);

    back = makeButton(u"视频库"_s, "galleryBack", Button::Quiet);
    back->setIcon(appearance::icon(Glyph::Back));
    back->setIconSize({14, 14});
    back->setFixedHeight(metric::segmentedHeight);
    back->setAccessibleName(u"返回视频库"_s);
    locationText = makeLabel(u"视频库"_s);
    locationText->hide();

    search = new QLineEdit;
    search->setObjectName("gallerySearch");
    search->setPlaceholderText(u"搜索视频"_s);
    search->setAccessibleName(u"搜索视频名称或文件夹"_s);
    search->setMinimumWidth(104);
    search->setMaximumWidth(200);
    appearance::setSearchField(*search, u"Ctrl+F"_s);
    searchTimer.setSingleShot(true);
    searchTimer.setInterval(kSearchDebounceMs);
    connect(&searchTimer, &QTimer::timeout, this, &Gallery::applySearchQuery);
    connect(search, &QLineEdit::returnPressed, this, [this] { searchTimer.stop(); applySearchQuery(); });

    controls = new QHBoxLayout;
    controls->setSpacing(space::small);
    heading = new ElidedLabel;
    heading->setTextFormat(Qt::PlainText);
    heading->setObjectName("galleryHeading");
    heading->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    appearance::setType(*heading, Type::LargeTitle);
    controls->addWidget(heading, 1);

    // Segmented search scope switcher (Video / Folder)
    searchScopeGroup = new appearance::SegmentedGroup(this);
    videoResults = makeButton(u"视频"_s, "videoResults");
    folderResults = makeButton(u"文件夹"_s, "folderResults");
    auto *scopeButtons = new QButtonGroup(this);
    for (auto *c : {videoResults, folderResults}) {
        c->setCheckable(true);
        scopeButtons->addButton(c);
        searchScopeGroup->addButton(c);
    }
    controls->addWidget(searchScopeGroup);

    const auto makeSort = [&](const char *id, const QString &a11y, QStringList items) {
        auto *box = new QComboBox;
        box->setObjectName(id);
        box->setAccessibleName(a11y);
        box->addItems(items);
        appearance::setField(*box);
        controls->addWidget(box);
        return box;
    };
    folderSort = makeSort("folderSort", u"文件夹排序"_s, {u"按总大小"_s, u"按视频数"_s, u"按相对路径"_s});
    videoSort = makeSort("videoSort", u"视频排序"_s, {u"按大小"_s, u"按名称"_s, u"最近修改"_s});
    layout->addLayout(controls);

    filters = new FilterBarContainer(this);
    new FilterFlowLayout(filters, space::small);
    layout->addWidget(filters);
    filters->hide();

    context = new QHBoxLayout;
    context->setSpacing(space::small);
    caption = new CaptionPillLabel(this);
    caption->setObjectName("galleryCaption");
    context->addWidget(caption);
    statusWarnIcon = new WarningIconWidget(this);
    statusWarnIcon->hide();
    context->addWidget(statusWarnIcon);
    statusLine = makeWrapLabel({}, "galleryStatus", Type::Detail);
    context->addWidget(statusLine, 1);
    layout->addLayout(context);

    auto *content = new QWidget;
    surface = new QStackedLayout(content);
    surface->setContentsMargins(0, 0, 0, 0);
    folders = new FolderCards(this);
    orderedFolders = new FolderOrder(this);
    orderedFolders->setSourceModel(folders);
    orderedFolders->sort(0);
    groups = makeGrid("folderCards", 210, false);
    groups->setModel(orderedFolders);
    groups->setItemDelegate(new CardDelegate(*this, groups));
    groups->setAccessibleName(u"有视频的文件夹"_s);
    videos = makeGrid("videoCards", 194, true);
    videos->setModel(&catalog);
    videos->setItemDelegate(new CardDelegate(*this, videos, &catalog, &thumbnailLookup));
    videos->setSelectionMode(QAbstractItemView::MultiSelection);
    videos->setAccessibleName(u"视频卡片，点击切换选择"_s);

    emptyPage = new QWidget;
    auto *blank = makeBlock(emptyPage, space::small, 0);
    blank->addStretch(4);
    emptyArt = new EmptyStateArt(emptyPage);
    blank->addWidget(emptyArt, 0, Qt::AlignHCenter);
    emptySpinner = new appearance::Spinner(28, emptyPage);
    emptySpinner->setRunning(false);
    emptySpinner->hide();
    blank->addWidget(emptySpinner, 0, Qt::AlignHCenter);
    empty = makeWrapLabel({}, "galleryEmpty", Type::Section);
    empty->setAlignment(Qt::AlignCenter);
    blank->addWidget(empty);
    emptyHelp = makeWrapLabel({}, nullptr, Type::Detail);
    emptyHelp->setAlignment(Qt::AlignCenter);
    appearance::setMuted(*emptyHelp, true);
    blank->addWidget(emptyHelp);
    blank->addStretch(5);

    surface->addWidget(groups);
    surface->addWidget(videos);
    surface->addWidget(emptyPage);
    layout->addWidget(content, 1);

    const auto openFolder = [this](const QModelIndex &i) {
        if (!i.isValid()) return;
        const auto target = i.data(Raw).toByteArray();
        if (current != Page::Folder || directory != target) showPage(Page::Folder, target);
    };
    connect(groups, &QListView::clicked, this, openFolder);
    connect(groups, &QListView::activated, this, openFolder);
    connect(back, &QPushButton::clicked, this, [this] {
        if (current == Page::Folder && !effectiveQuery.isEmpty()) {
            const QSignalBlocker b(search); search->clear(); effectiveQuery.clear(); orderedFolders->search({});
        }
        showPage(Page::Home);
    });
    connect(folderResults, &QPushButton::clicked, this, [this] { showPage(Page::Home); });
    connect(videoResults, &QPushButton::clicked, this, [this] { showPage(Page::SearchVideos); });
    connect(search, &QLineEdit::textEdited, this, [this](const QString &t) {
        if (t.trimmed().isEmpty() || catalog.count() < 2000) { searchTimer.stop(); applySearchQuery(); }
        else searchTimer.start();
    });
    connect(search, &QLineEdit::textChanged, this, [this](const QString &) {
        if (!search->isModified()) { searchTimer.stop(); applySearchQuery(); }
    });
    connect(folderSort, &QComboBox::currentIndexChanged, orderedFolders, &FolderOrder::order);
    connect(videoSort, &QComboBox::currentIndexChanged, this, [this](int i) {
        catalog.sort(i == 1 ? CatalogModel::Name : i == 2 ? CatalogModel::Modified : CatalogModel::Size,
                     i == 1 ? Qt::AscendingOrder : Qt::DescendingOrder);
    });

    // Top-bar segmented Video | Image switcher (preserves QPushButton & exact objectNames)
    modeGroup = new appearance::SegmentedGroup(this);
    modeGroup->setProperty("psNoDrag", true);
    videoMode = makeButton(u"视频"_s, "mediaVideo");
    imageMode = makeButton(u"图片"_s, "mediaImage");
    videoMode->setIcon(appearance::icon(Glyph::Video));
    videoMode->setIconSize({14, 14});
    imageMode->setIcon(appearance::icon(Glyph::Image));
    imageMode->setIconSize({14, 14});
    auto *modes = new QButtonGroup(this);
    for (auto *m : {videoMode, imageMode}) {
        m->setCheckable(true);
        modes->addButton(m);
        modeGroup->addButton(m);
    }
    videoMode->setAccessibleName(u"切换到视频库"_s);
    imageMode->setAccessibleName(u"切换到图片库"_s);
    videoMode->setChecked(true);
    connect(videoMode, &QPushButton::clicked, this, [this] { emit mediaKindRequested(MediaKind::Video); });
    connect(imageMode, &QPushButton::clicked, this, [this] { emit mediaKindRequested(MediaKind::Image); });

    connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, &Gallery::applyTheme);
    applyTheme();
    showPage(Page::Home);
}

void Gallery::applyTheme() {
    const auto &t = appearance::tokens();
    auto syncGridSurface = [&](QListView *view) {
        if (!view) return;
        if (!appearance::usesSystemPalette()) {
            QPalette pal = view->palette();
            pal.setColor(QPalette::Base, t.contentBg);
            pal.setColor(QPalette::Window, t.contentBg);
            view->setPalette(pal);
            if (view->viewport()) {
                QPalette vp = view->viewport()->palette();
                vp.setColor(QPalette::Base, t.contentBg);
                vp.setColor(QPalette::Window, t.contentBg);
                view->viewport()->setPalette(vp);
                view->viewport()->setAutoFillBackground(true);
                view->viewport()->update();
            }
        } else if (view->viewport()) {
            view->setPalette(QPalette());
            view->viewport()->setPalette(QPalette());
            view->viewport()->update();
        }
        view->update();
    };
    syncGridSurface(groups);
    syncGridSurface(videos);

    if (statusLine) {
        auto p = statusLine->palette();
        p.setColor(QPalette::WindowText, appearance::statusColors(statusWarning ? Status::Warning : Status::Neutral).ink);
        statusLine->setPalette(p);
    }
    if (statusWarnIcon) statusWarnIcon->update();
    if (filters) filters->update();
    if (caption) caption->update();
    if (emptyArt) emptyArt->update();
    if (emptyHelp) appearance::setMuted(*emptyHelp, true);
}

qsizetype Gallery::folderCount() const { return folders->rowCount(); }

void Gallery::applySearchQuery() {
    const auto next = search->text().trimmed();
    if (effectiveQuery == next) return;
    if (current == Page::Folder) { effectiveQuery = next; emit contextChanged(); updateCopy(); return; }
    const bool wasEmpty = effectiveQuery.isEmpty();
    if (wasEmpty) folderScroll = groups->verticalScrollBar()->value();
    effectiveQuery = next; orderedFolders->search(effectiveQuery);
    showPage(effectiveQuery.isEmpty() ? Page::Home : wasEmpty ? Page::SearchVideos : current);
    if (effectiveQuery.isEmpty()) { groups->doItemsLayout(); groups->verticalScrollBar()->setValue(folderScroll); }
}

void Gallery::setMediaKind(MediaKind value) {
    if (kind == value) return;
    kind = value;
    const auto label = mediaLabel(kind);
    (kind == MediaKind::Image ? imageMode : videoMode)->setChecked(true);
    folders->kind = kind;
    groups->setAccessibleName(u"有%1的文件夹"_s.arg(label));
    videos->setAccessibleName(u"%1卡片，点击切换选择"_s.arg(label));
    locationText->setText(label + u"库"_s);
    search->setPlaceholderText(u"搜索%1"_s.arg(label));
    search->setAccessibleName(u"搜索%1名称或文件夹"_s.arg(label));
    folderSort->setItemText(1, u"按%1数"_s.arg(label));
    videoSort->setAccessibleName(u"%1排序"_s.arg(label));
    videoResults->setText(label);
    searchTimer.stop();
    const QSignalBlocker block(search); search->clear(); effectiveQuery.clear(); orderedFolders->search({});
}

void Gallery::showPage(Page page, QByteArray parent, QString previousTitle) {
    if (page == Page::Folder && current == Page::Home) returnScroll = groups->verticalScrollBar()->value();
    const bool returning = page == Page::Home && current == Page::Folder && returnScroll >= 0;
    current = page; directory = std::move(parent);
    const bool inFolder = page == Page::Folder, searching = !effectiveQuery.isEmpty() && !inFolder;
    back->setText(searching ? u"文件夹结果"_s : mediaLabel(kind) + u"库"_s);
    back->setAccessibleName(u"返回 · %1"_s.arg(back->text()));
    folderTitle = inFolder ? folders->title(directory) : QString{};
    if (inFolder && folderTitle.isEmpty()) folderTitle = previousTitle.isEmpty() ? displayPath(directory) : previousTitle;
    heading->setFullText(inFolder ? folderTitle : searching ? u"搜索结果"_s : u"文件夹"_s);
    setSearchAvailable(searchAvailable);
    if (searchScopeGroup) searchScopeGroup->setVisible(searching);
    folderResults->setVisible(searching);
    videoResults->setVisible(searching);
    folderResults->setChecked(page == Page::Home);
    videoResults->setChecked(page == Page::SearchVideos);
    folderSort->setVisible(page == Page::Home);
    videoSort->setVisible(page != Page::Home);
    filters->setVisible(page != Page::Home);
    emit contextChanged(); updateCopy();
    if (returning) {
        const auto pos = std::exchange(returnScroll, -1);
        QTimer::singleShot(0, this, [this, pos, media = kind] {
            if (media == kind && current == Page::Home && surface->currentWidget() == groups) {
                groups->doItemsLayout(); groups->verticalScrollBar()->setValue(pos);
            }
        });
    }
}

void Gallery::reset() {
    searchTimer.stop(); folderScroll = 0; returnScroll = -1; folders->reset();
    showPage(effectiveQuery.isEmpty() ? Page::Home : Page::SearchVideos);
}

Gallery::View Gallery::captureView() const {
    return {current, directory, search->text(), folderTitle, groups->verticalScrollBar()->value(), returnScroll, folderScroll};
}

void Gallery::restoreView(const View &v) {
    searchTimer.stop(); const QSignalBlocker block(search); search->setText(v.query);
    effectiveQuery = v.query.trimmed(); orderedFolders->search(effectiveQuery); folderScroll = v.homePosition;
    showPage(v.page, v.directory, v.folderTitle); returnScroll = v.returnPosition;
    if (v.page == Page::Home) { groups->doItemsLayout(); groups->verticalScrollBar()->setValue(v.groupPosition); }
}

void Gallery::upsert(const BoundRoot &bound, const QVector<DirectoryGroup> &batch) {
    QPersistentModelIndex anchor;
    if (groups->verticalScrollBar()->value() && current == Page::Home && surface->currentWidget() == groups) anchor = groups->indexAt({15, 4});
    const int top = anchor.isValid() ? groups->visualRect(anchor).top() : 0;
    folders->upsert(bound, batch);
    if (anchor.isValid()) {
        groups->scrollTo(anchor, QAbstractItemView::PositionAtTop);
        auto *sb = groups->verticalScrollBar(); sb->setValue(sb->value() + groups->visualRect(anchor).top() - top);
    }
    updateCopy();
}

void Gallery::installToolbar(QHBoxLayout &location, QHBoxLayout &tools) {
    location.addWidget(modeGroup);
    location.addWidget(back);
    tools.insertWidget(0, search, 1);
}

void Gallery::setSearchAvailable(bool available) {
    searchAvailable = available;
    const bool hasBack = available && current != Page::Home;
    back->setVisible(hasBack);
    locationText->hide();
    search->setEnabled(available);
    search->setToolTip(current == Page::Folder ? u"在当前文件夹内搜索%1"_s.arg(mediaLabel(kind)) : search->accessibleName());
}

void Gallery::setModeSwitchEnabled(bool enabled) {
    videoMode->setEnabled(enabled);
    imageMode->setEnabled(enabled);
    if (modeGroup) modeGroup->setEnabled(enabled);
    const auto tip = enabled ? QString{} : u"请先选择连接方式"_s;
    videoMode->setToolTip(tip);
    imageMode->setToolTip(tip);
    if (!enabled) (kind == MediaKind::Image ? imageMode : videoMode)->setChecked(true);
}

void Gallery::updateState(const LibraryState &state, const QString &status, bool busy, bool updating) {
    phase = state.phase;
    QStringList scope; int external = 0, gaps = 0; bool mainCovered = false;
    for (const auto &v : state.volumes) {
        QString out;
        switch (v.phase) {
        case ScanPhase::Waiting: out = u"尚未扫描"_s; if (!busy) ++gaps; break;
        case ScanPhase::Scanning: out = u"正在扫描"_s; break;
        case ScanPhase::Complete: case ScanPhase::Empty: out = u"已扫描"_s; if (v.root.primary) mainCovered = true; else ++external; break;
        case ScanPhase::Unsupported: out = u"暂不支持访问此存储"_s; ++gaps; break;
        case ScanPhase::Disconnected: out = u"设备已断开"_s; ++gaps; break;
        case ScanPhase::Cancelled: out = u"已停止扫描"_s; ++gaps; break;
        case ScanPhase::Timeout: out = u"读取超时"_s; ++gaps; break;
        default: out = v.issue == ScanIssue::Permission ? u"路径不可访问"_s : v.issue == ScanIssue::Protocol ? u"扫描结果不完整"_s : u"部分或全部未读"_s; ++gaps; break;
        }
        scope << u"%1：%2"_s.arg(displayPath(v.root.path), out);
    }
    auto summary = status;
    if (current != Page::Folder && !busy && (mainCovered || external || gaps)) {
        QStringList covered;
        if (mainCovered) covered << u"手机内部存储"_s;
        if (external) covered << u"%1 张外置存储卡"_s.arg(external);
        if (!covered.isEmpty()) summary += u" · 已扫描 %1"_s.arg(covered.join(u"和"_s));
        if (gaps) summary += u" · %1 个位置未能完整读取"_s.arg(gaps);
    }
    statusLine->setText(summary);
    statusLine->setToolTip(Qt::convertFromPlainText(scope.join(u'\n')));
    statusWarning = (phase == ScanPhase::Disconnected || phase == ScanPhase::Partial || phase == ScanPhase::Timeout);
    if (statusWarnIcon) statusWarnIcon->setVisible(statusWarning && !summary.isEmpty());
    auto p = statusLine->palette();
    p.setColor(QPalette::WindowText, appearance::statusColors(statusWarning ? Status::Warning : Status::Neutral).ink);
    statusLine->setPalette(p);
    scanning = busy; filtering = updating;
    if (scanSpinner) {
        scanSpinner->setVisible(scanning);
        scanSpinner->setRunning(scanning);
    }
    updateCopy();
}

void Gallery::installFilters(QList<QWidget *> widgets) {
    auto *flow = filters->layout();
    for (auto *w : widgets) flow->addWidget(w);
}

void Gallery::installScanControls(QPushButton *refresh, QPushButton *stop) {
    controls->addWidget(refresh);
    scanSpinner = new appearance::Spinner(16, this);
    scanSpinner->setRunning(false);
    scanSpinner->hide();
    controls->addWidget(scanSpinner);
    controls->addWidget(stop);
}

void Gallery::updateCopy() {
    const auto label = mediaLabel(kind);
    const bool home = current == Page::Home;
    const int count = home ? orderedFolders->rowCount() : catalog.rowCount();
    caption->setText(home ? u"%1 个文件夹"_s.arg(count) : filtering ? u"正在更新列表…"_s : u"%1 个%2"_s.arg(count).arg(label));
    caption->updateGeometry();
    QWidget *vis = count && (home || !filtering) ? (home ? groups : videos) : nullptr;
    if (filtering && !home && surface->currentWidget() == videos && count) vis = videos;
    const bool opening = current == Page::Folder && vis == videos && surface->currentWidget() != videos;
    surface->setCurrentWidget(vis ? vis : emptyPage);
    if (opening) videos->setFocus(Qt::OtherFocusReason);
    if (vis) {
        if (emptySpinner) emptySpinner->setRunning(false);
        return;
    }
    QString title, help;
    const bool busyEmpty = (filtering && !home) || scanning;
    if (filtering && !home) title = u"正在更新%1列表…"_s.arg(label);
    else if (scanning) { title = current == Page::Folder ? u"正在读取当前文件夹"_s : u"正在扫描%1库"_s.arg(label); if (current != Page::Folder) help = u"相册较大时首次遍历可能需要十余秒，找到的文件夹和%1会陆续显示。"_s.arg(label); }
    else if (!home && catalog.emptyBecauseVideoMetadataUnread()) { title = u"当前范围的视频尚未读取规格信息"_s; help = u"将筛选切到「尚未读取」或点「清除筛选」，再选中视频并点「读取完整预览」。"_s; }
    else if (!home && catalog.emptyBecauseImageDimensionsUnread()) { title = u"当前范围的图片尚未读取像素尺寸"_s; help = u"图片需先选中并点「读取图片预览」获取像素尺寸；可先将筛选切到「尚未读取」或点「清除筛选」。"_s; }
    else if (!effectiveQuery.isEmpty()) { title = home ? u"没有匹配的文件夹"_s : u"没有匹配的%1"_s.arg(label); help = u"换个关键词，或清除搜索。"_s; }
    else { title = u"没有可显示的%1"_s.arg(label); if (phase == ScanPhase::Empty && current != Page::Folder) help = u"手机存储里没有找到可支持的%1文件。"_s.arg(label); }

    if (emptySpinner) {
        emptySpinner->setVisible(busyEmpty);
        emptySpinner->setRunning(busyEmpty);
    }
    if (emptyArt) {
        emptyArt->setVisible(!busyEmpty);
        const bool searchEmpty = !effectiveQuery.isEmpty() ||
            (!home && (catalog.emptyBecauseVideoMetadataUnread() || catalog.emptyBecauseImageDimensionsUnread()));
        static_cast<EmptyStateArt *>(emptyArt)->setKind(searchEmpty ? Illustration::EmptySearch : Illustration::EmptyFolder);
    }
    empty->setText(title);
    emptyHelp->setText(help);
    emptyHelp->setVisible(!help.isEmpty());
}

void Gallery::setThumbnailLookup(std::function<ThumbnailState(const CatalogRow &)> lookup) { thumbnailLookup = std::move(lookup); repaintThumbnails(); }
void Gallery::repaintThumbnails() { videos->viewport()->update(); }

QVector<int> Gallery::visibleRows() const {
    const auto b = videos->viewport()->rect();
    if (!videos->isVisible() || current == Page::Home || b.isEmpty()) return {};
    const int dx = qMax(1, videos->gridSize().width() / 2), dy = qMax(1, videos->gridSize().height() / 2);
    QSet<int> rows;
    for (int y = 0;; y = qMin(y + dy, b.bottom())) {
        for (int x = 0;; x = qMin(x + dx, b.right())) {
            if (const auto item = videos->indexAt({x, y}); item.isValid()) rows.insert(item.row());
            if (x == b.right()) break;
        }
        if (y == b.bottom()) break;
    }
    QVector<int> out(rows.begin(), rows.end()); std::sort(out.begin(), out.end()); return out;
}

QVector<QByteArray> Gallery::visibleMediaKeys() const {
    QVector<QByteArray> keys;
    for (const int row : visibleRows()) if (const int id = catalog.idAt(row); id >= 0 && catalog.entry(id).mtp) keys << catalog.entry(id).key();
    return keys;
}
}
