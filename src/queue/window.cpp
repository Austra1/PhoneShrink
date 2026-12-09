#include "queue/window.h"
#include "media/desk.h"
#include "runtime/local_path.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/tokens.h"
#include "ui/appearance/widgets.h"
#include "ui/dialogs.h"
#include <QAbstractTableModel>
#include <QAction>
#include <QButtonGroup>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHideEvent>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QScopeGuard>
#include <QScreen>
#include <QScrollArea>
#include <QStandardPaths>
#include <QStyledItemDelegate>
#include <QTabBar>
#include <QTableView>
#include <QTextDocument>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <cmath>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace phoneshrink::queue {
namespace {
using namespace Qt::StringLiterals;
namespace ap = phoneshrink::appearance;

enum Tab { Drafts = 0, Execution = 1, History = 2 };

enum JobRole {
    JobKindRole = Qt::UserRole + 1,
    JobOutputModeRole,
    JobStateRole,
    JobIsRestoreRole,
    JobInputBytesRole,
    JobOutputBytesRole,
    JobHasAssetRole,
    JobHasBackupRole,
    JobSubtitleRole,
};

QString sizeText(qint64 bytes) {
    if (bytes < 0) return u"—"_s;
    constexpr double kb = 1024.0, mb = kb * 1024.0, gb = mb * 1024.0;
    if (bytes >= gb) return QStringLiteral("%1 GiB").arg(bytes / gb, 0, 'f', 2);
    if (bytes >= mb) return QStringLiteral("%1 MiB").arg(bytes / mb, 0, 'f', 1);
    if (bytes >= kb) return QStringLiteral("%1 KiB").arg(bytes / kb, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(bytes);
}

QString rateText(double bytesPerSec) {
    if (!std::isfinite(bytesPerSec) || bytesPerSec <= 0.0) return {};
    constexpr double kb = 1024.0, mb = kb * 1024.0, gb = mb * 1024.0;
    if (bytesPerSec >= gb) return QStringLiteral("%1 GiB/s").arg(bytesPerSec / gb, 0, 'f', 2);
    if (bytesPerSec >= mb) return QStringLiteral("%1 MiB/s").arg(bytesPerSec / mb, 0, 'f', 1);
    if (bytesPerSec >= kb) return QStringLiteral("%1 KiB/s").arg(bytesPerSec / kb, 0, 'f', 1);
    return QStringLiteral("%1 B/s").arg(qRound64(bytesPerSec));
}

QString etaText(double sec) {
    if (!std::isfinite(sec) || sec < 0.0) return {};
    const qint64 totalSec = qMax<qint64>(0, qRound64(sec));
    const qint64 h = totalSec / 3600;
    const qint64 m = (totalSec % 3600) / 60;
    const qint64 s = totalSec % 60;
    if (h > 0) return QStringLiteral("%1:%2:%3").arg(h, 2, 10, QChar('0')).arg(m, 2, 10, QChar('0')).arg(s, 2, 10, QChar('0'));
    return QStringLiteral("%1:%2").arg(m, 2, 10, QChar('0')).arg(s, 2, 10, QChar('0'));
}

QString saveFilterFor(const QString &suggestion) {
    const auto ext = QFileInfo(suggestion).suffix().toLower();
    if (ext == u"mp4") return u"MP4 视频 (*.mp4);;所有文件 (*.*)"_s;
    if (ext == u"jpg" || ext == u"jpeg" || ext == u"jpe") return u"JPEG 图片 (*.jpg *.jpeg *.jpe);;所有文件 (*.*)"_s;
    if (ext == u"png") return u"PNG 图片 (*.png);;所有文件 (*.*)"_s;
    if (ext == u"webp") return u"WebP 图片 (*.webp);;所有文件 (*.*)"_s;
    if (ext == u"tif" || ext == u"tiff") return u"TIFF 图片 (*.tiff *.tif);;所有文件 (*.*)"_s;
    if (ext == u"heic" || ext == u"heif") return u"HEIF 图片 (*.heic *.heif);;所有文件 (*.*)"_s;
    if (ext == u"avif") return u"AVIF 图片 (*.avif);;所有文件 (*.*)"_s;
    if (!ext.isEmpty()) return QStringLiteral("%1 文件 (*.%2);;所有文件 (*.*)").arg(ext.toUpper(), ext);
    return u"所有文件 (*.*)"_s;
}

QString jobName(const Job &j) { return QString::fromUtf8(j.inputName()).section(u'/', -1); }

QString jobFolderHint(const Job &j) {
    if (!j.sourceFolder.isEmpty()) return j.sourceFolder;
    const QString full = QString::fromUtf8(j.inputName());
    const int slash = full.lastIndexOf(u'/');
    if (slash > 0) {
        QString dir = full.left(slash);
        if (dir.startsWith(u"/storage/emulated/0/"_s)) dir = dir.mid(20);
        return dir;
    }
    return reviewDeviceLabel(j);
}

QString targetLabel(const Job &j) {
    if (j.restore()) return u"还原到电脑："_s + QFileInfo(j.target).fileName();
    if (j.mode == OutputMode::Computer) return u"电脑："_s + QFileInfo(j.target).fileName();
    if (j.mode == OutputMode::PhoneCopy && j.phoneTarget) return u"手机副本："_s + j.phoneTarget->name;
    return u"替换手机原件"_s;
}

QString safeLeafWithExt(const QString &sourceName, const QString &fallback, const QString &ext) {
    const auto dot = sourceName.lastIndexOf(u'.');
    const auto base = safeName(dot > 0 ? sourceName.left(dot) : sourceName, fallback, false);
    const auto room = MaxSafeName - ext.size();
    if (room < 1) return fallback + ext;
    auto stem = base;
    if (stem.size() > room) stem.truncate(room);
    if (!stem.isEmpty() && QChar(stem.back()).isHighSurrogate()) stem.chop(1);
    while (stem.endsWith(u' ') || stem.endsWith(u'.')) stem.chop(1);
    return (stem.isEmpty() ? QStringLiteral("_") : stem) + ext;
}

bool inTab(const Job &j, int tab) {
    if (tab == Drafts) return j.draft && j.state == State::Queued;
    return tab == Execution ? (!j.draft && !j.final()) : (!j.draft && j.final());
}

ap::Status statusForState(State s) {
    switch (s) {
    case State::Running: return ap::Status::Active;
    case State::Completed: return ap::Status::Success;
    case State::NeedsReview:
    case State::Paused: return ap::Status::Warning;
    case State::Failed: return ap::Status::Danger;
    case State::Queued:
    case State::Skipped:
    case State::Cancelled:
    default: return ap::Status::Neutral;
    }
}

QIcon iconForRole(ap::Glyph glyph, ap::Button role) {
    if (ap::usesSystemPalette()) return ap::icon(glyph);
    if (role == ap::Button::Primary) return ap::icon(glyph, ap::tokens().onAccent);
    if (role == ap::Button::Danger) return ap::icon(glyph, ap::tokens().dangerInk);
    return ap::icon(glyph);
}

void setElidedOrLabelText(QLabel *label, const QString &text) {
    if (!label) return;
    if (auto *el = qobject_cast<ap::ElidedLabel *>(label)) el->setFullText(text);
    else label->setText(text);
}

void applyTextEditTheme(QPlainTextEdit *edit, bool insideCard) {
    if (!edit) return;
    if (ap::usesSystemPalette()) {
        edit->setStyleSheet({});
        edit->setFrameShape(insideCard ? QFrame::NoFrame : QFrame::StyledPanel);
        return;
    }
    const auto &t = ap::tokens();
    if (insideCard) {
        edit->setFrameShape(QFrame::NoFrame);
        edit->viewport()->setAutoFillBackground(false);
        edit->setStyleSheet(QStringLiteral(
            "QPlainTextEdit { background: transparent; border: none; color: %1; padding: 0px; }")
            .arg(t.textPrimary.name()));
    } else {
        edit->setFrameShape(QFrame::NoFrame);
        edit->setStyleSheet(QStringLiteral(
            "QPlainTextEdit { background-color: %1; color: %2; border: 1px solid %3; "
            "border-radius: 8px; padding: 8px 10px; }")
            .arg(t.wellBg.name(), t.textPrimary.name(), t.hairline.name()));
    }
}

void configureChoiceBox(QMessageBox &box, QMessageBox::Icon icon, const QString &title, const QString &text) {
    box.setWindowTitle(title);
    box.setText(text);
    box.setTextFormat(Qt::PlainText);
    if (const QPixmap pm = phoneshrink::messageIconPixmap(icon, box.devicePixelRatioF()); !pm.isNull()) {
        box.setIconPixmap(pm);
    } else {
        box.setIcon(icon);
    }
    ap::syncNativeWindowTheme(box);
}

// Lightweight live-themed Lucide glyph widget for status bars & dialog headers.
class GlyphWidget final : public QWidget {
public:
    explicit GlyphWidget(ap::Glyph glyph, int px = 14, QWidget *parent = nullptr)
        : QWidget(parent), glyph_(glyph), px_(px) {
        setFixedSize(px_, px_);
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, this, [this] { update(); });
    }

    void set(ap::Glyph glyph, ap::Status status) {
        glyph_ = glyph;
        status_ = status;
        useStatus_ = true;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const QColor ink = useStatus_ ? ap::statusColors(status_).ink : ap::tokens().textSecondary;
        ap::paintGlyph(p, rect(), glyph_, ink);
    }

private:
    ap::Glyph glyph_;
    int px_ = 14;
    ap::Status status_ = ap::Status::Neutral;
    bool useStatus_ = false;
};

// Custom-painted horizontal surface bar (transfer strip / bottom status bar / dark stage header)
// that tracks ThemeBus live without hardcoded colors.
class SurfaceBar final : public QWidget {
public:
    enum class Kind { TransferStrip, StatusBar, StageHeader };

    explicit SurfaceBar(Kind kind, QWidget *parent = nullptr) : QWidget(parent), kind_(kind) {
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, this, [this] { update(); });
    }

    void setActiveTint(bool active) {
        if (activeTint_ == active) return;
        activeTint_ = active;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = ap::tokens();
        const qreal dpr = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
        auto snap = [dpr](qreal v) { return (std::floor(v * dpr) + 0.5) / dpr; };

        QPainter p(this);
        QColor bg = t.windowBg;
        if (t.highContrast) {
            bg = palette().color(QPalette::Window);
        } else if (kind_ == Kind::TransferStrip) {
            bg = activeTint_ ? t.activeSurface : t.sidebarBg;
        } else if (kind_ == Kind::StatusBar) {
            bg = t.statusBarBg;
        } else {
            bg = t.chromeBg;
        }
        p.fillRect(rect(), bg);

        p.setPen(QPen(t.highContrast ? palette().color(QPalette::Mid) : t.hairline, 1.0));
        if (kind_ == Kind::StatusBar) {
            const qreal y = snap(0.0);
            p.drawLine(QPointF(0.0, y), QPointF(width(), y));
        } else {
            const qreal y = snap(height() - 1.0);
            p.drawLine(QPointF(0.0, y), QPointF(width(), y));
        }
    }

private:
    Kind kind_;
    bool activeTint_ = false;
};

// Vertical 1px hairline separator for logically grouped action buttons.
class VHairline final : public QWidget {
public:
    explicit VHairline(int h = 18, QWidget *parent = nullptr) : QWidget(parent) {
        setFixedSize(1, h);
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, this, [this] { update(); });
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const auto &t = ap::tokens();
        p.fillRect(rect(), t.highContrast ? palette().color(QPalette::Mid) : t.hairline);
    }
};

// Live-themed cinema stage scroll area for Quick Look photo review (always dark mediaStageBg unless HC).
class CinemaStageScroll final : public QScrollArea {
public:
    explicit CinemaStageScroll(QWidget *parent = nullptr) : QScrollArea(parent) {
        setFrameShape(QFrame::NoFrame);
        setWidgetResizable(true);
        setAlignment(Qt::AlignCenter);
        applyStageTheme();
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, this, [this] { applyStageTheme(); });
    }

    void applyStageTheme() {
        if (ap::usesSystemPalette()) {
            setStyleSheet({});
            return;
        }
        const QString bg = ap::tokens().mediaStageBg.name();
        setStyleSheet(QStringLiteral(
            "QScrollArea { background-color: %1; border: none; } "
            "QScrollArea > QWidget > QWidget { background-color: %1; }").arg(bg));
        if (viewport()) viewport()->update();
    }
};

// Helper for attaching Dialog WindowChrome and returning the padded body layout.
struct DialogShell {
    ap::WindowChrome *chrome = nullptr;
    QVBoxLayout *root = nullptr;
    QVBoxLayout *body = nullptr;
};

DialogShell buildDialogShell(QDialog *dlg, const QString &title, ap::WindowChrome::Kind kind = ap::WindowChrome::Kind::Dialog,
                             bool showIcon = true, bool maximizable = false, int height = 0) {
    dlg->setWindowTitle(title);
    ap::WindowChrome::Options opts;
    opts.kind = kind;
    opts.showIcon = showIcon;
    opts.showTitle = true;
    opts.minimizable = false;
    opts.maximizable = maximizable;
    opts.height = height;
    auto *chrome = ap::WindowChrome::attach(dlg, opts);
    auto *root = new QVBoxLayout(dlg);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    if (chrome) chrome->insertIntoLayout(root);

    auto *bodyWidget = new QWidget(dlg);
    auto *body = new QVBoxLayout(bodyWidget);
    body->setContentsMargins(ap::space::outer, ap::space::section, ap::space::outer, ap::space::section);
    body->setSpacing(ap::space::related);
    root->addWidget(bodyWidget, 1);
    return {chrome, root, body};
}

} // namespace

QString formatBytes(qint64 bytes) { return sizeText(bytes); }

QString progressCaption(const Progress &p) {
    if (p.phase.isEmpty()) return {};
    QString text = p.phase;
    if (p.unit == u"B"_s) {
        const bool validTotal = std::isfinite(p.total) && p.total > 0.0;
        const bool validDone = std::isfinite(p.done) && p.done >= 0.0;
        if (validTotal && validDone) {
            const double clamped = qMin(p.done, p.total);
            text += QStringLiteral(" · %1 / %2").arg(sizeText(qRound64(clamped)), sizeText(qRound64(p.total)));
            text += QStringLiteral(" · %1%").arg(qBound(0, int((clamped / p.total) * 100.0 + 0.5), 100));
        } else if (validDone && p.done > 0.0) {
            text += QStringLiteral(" · %1").arg(sizeText(qRound64(p.done)));
        }
        if (std::isfinite(p.speed) && p.speed > 0.0) {
            if (const auto r = rateText(p.speed); !r.isEmpty()) text += u" · "_s + r;
        }
        if (p.eta && std::isfinite(*p.eta) && *p.eta >= 0.0) {
            if (const auto e = etaText(*p.eta); !e.isEmpty()) text += u" · 剩余 "_s + e;
        }
        return text;
    }
    if (!p.encoder.isEmpty()) text += u" · "_s + p.encoder;
    if (std::isfinite(p.done) && std::isfinite(p.total) && p.total > 0.0)
        text += QStringLiteral(" · %1%").arg(qBound(0, int((p.done / p.total) * 100.0 + 0.5), 100));
    if (std::isfinite(p.speed) && p.speed > 0.01)
        text += QStringLiteral(" · %1x").arg(p.speed, 0, 'f', 2);
    if (p.eta && std::isfinite(*p.eta) && *p.eta >= 0.0) {
        if (const auto e = etaText(*p.eta); !e.isEmpty()) text += u" · 剩余 "_s + e;
    }
    return text;
}

class JobTable final : public QAbstractTableModel {
public:
    explicit JobTable(const Queue &q, QObject *parent = nullptr) : QAbstractTableModel(parent), queue(q) {}
    void setTab(int t) { tab = t; reload(); }
    void reload() {
        beginResetModel();
        rows.clear();
        for (const auto &j : queue.jobs()) if (inTab(j, tab)) rows.push_back(j.id);
        endResetModel();
    }
    QString idAt(int row) const { return row >= 0 && row < rows.size() ? rows[row] : QString{}; }
    int rowOf(const QString &id) const { return int(rows.indexOf(id)); }
    int rowCount(const QModelIndex &p = {}) const override { return p.isValid() ? 0 : int(rows.size()); }
    int columnCount(const QModelIndex &p = {}) const override { return p.isValid() ? 0 : 5; }
    QVariant headerData(int section, Qt::Orientation o, int role) const override {
        if (o != Qt::Horizontal) return {};
        if (role == Qt::TextAlignmentRole) {
            return section == 1 ? int(Qt::AlignRight | Qt::AlignVCenter) : int(Qt::AlignLeft | Qt::AlignVCenter);
        }
        if (role != Qt::DisplayRole) return {};
        static const QStringList headers{u"文件"_s, u"大小"_s, u"输出方式"_s, u"状态"_s, u"说明"_s};
        return section >= 0 && section < headers.size() ? headers[section] : QVariant{};
    }
    QVariant data(const QModelIndex &idx, int role) const override {
        if (!idx.isValid() || idx.row() >= rows.size()) return {};
        const Job *found = findJob(rows[idx.row()]);
        if (!found) return {};
        const Job &j = *found;

        if (role == Qt::DisplayRole) {
            switch (idx.column()) {
            case 0: return jobName(j);
            case 1: return sizeText(qint64(j.inputBytes()));
            case 2: return targetLabel(j);
            case 3: return stateText(j);
            case 4: return j.detail;
            }
            return {};
        }
        if (role == Qt::ToolTipRole) {
            switch (idx.column()) {
            case 0: return QString::fromUtf8(j.inputName());
            case 2: return j.mode == OutputMode::Computer && !j.target.isEmpty()
                               ? QDir::toNativeSeparators(j.target)
                               : targetLabel(j);
            case 4: return j.detail;
            default: return {};
            }
        }
        switch (role) {
        case JobKindRole: return int(j.kind);
        case JobOutputModeRole: return int(j.mode);
        case JobStateRole: return int(j.state);
        case JobIsRestoreRole: return j.restore();
        case JobInputBytesRole: return qint64(j.inputBytes());
        case JobOutputBytesRole: return j.asset.valid() ? j.asset.bytes : qint64(-1);
        case JobHasAssetRole: return j.asset.valid();
        case JobHasBackupRole: return j.hasLocalBackup();
        case JobSubtitleRole: {
            QString sub = jobFolderHint(j);
            if (j.hasLocalBackup()) {
                sub = sub.isEmpty() ? u"含原件备份"_s : (sub + u" · 含原件备份"_s);
            }
            return sub;
        }
        default: return {};
        }
    }

private:
    const Job *findJob(const QString &id) const {
        for (const auto &j : queue.jobs()) if (j.id == id) return &j;
        return nullptr;
    }
    const Queue &queue;
    int tab = Drafts;
    QStringList rows;
};

// Activity Monitor / Finder-inspired queue row delegate with inset rounded selection highlight,
// crisp Lucide media icons, tabular sizes + savings ratio, output tags, and semantic status pills.
class QueueTableDelegate final : public QStyledItemDelegate {
public:
    explicit QueueTableDelegate(QObject *parent = nullptr) : QStyledItemDelegate(parent) {}

    void setHoveredRow(int row) { hoveredRow_ = row; }
    int hoveredRow() const { return hoveredRow_; }

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        const QSize base = QStyledItemDelegate::sizeHint(option, index);
        const QFontMetrics fm(option.font);
        return QSize(base.width(), qMax(42, fm.height() * 2 + 12));
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        if (!painter || !index.isValid()) return;
        const auto &t = ap::tokens();
        const int col = index.column();
        const bool selected = option.state & QStyle::State_Selected;
        const bool active = option.state & QStyle::State_Active;
        const bool hovered = !selected && (hoveredRow_ == index.row());
        const bool hasFocus = option.state & QStyle::State_HasFocus;
        const qreal dpr = (painter->device() && painter->device()->devicePixelRatioF() > 0.0)
                              ? painter->device()->devicePixelRatioF()
                              : 1.0;

        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);

        // 1. Row background + seamless multi-column inset rounded highlight capsule
        painter->setClipRect(option.rect);
        const QColor rowBase = t.highContrast ? option.palette.color(QPalette::Base) : t.contentBg;
        painter->fillRect(option.rect, rowBase);

        if (selected || hovered) {
            constexpr qreal insetX = 6.0;
            constexpr qreal insetY = 2.0;
            constexpr qreal rad = 6.0;
            QRectF pill;
            if (col == 0) {
                pill = QRectF(option.rect.left() + insetX, option.rect.top() + insetY,
                              option.rect.width() - insetX + 12.0, option.rect.height() - insetY * 2.0);
            } else if (col == 4) {
                pill = QRectF(option.rect.left() - 12.0, option.rect.top() + insetY,
                              option.rect.width() + 12.0 - insetX, option.rect.height() - insetY * 2.0);
            } else {
                pill = QRectF(option.rect.left() - 2.0, option.rect.top() + insetY,
                              option.rect.width() + 4.0, option.rect.height() - insetY * 2.0);
            }
            const QColor fill = t.highContrast
                                    ? (selected ? option.palette.color(QPalette::Highlight)
                                                : option.palette.color(QPalette::AlternateBase))
                                    : selected ? (active ? t.selectionBg : t.selectionInactiveBg)
                                               : t.hoverBg;
            painter->setPen(Qt::NoPen);
            painter->setBrush(fill);
            if (col == 0 || col == 4) {
                painter->drawRoundedRect(pill, rad, rad);
            } else {
                painter->drawRect(pill);
            }
            if (hasFocus && selected && col == 0) {
                painter->setPen(QPen(t.highContrast ? option.palette.color(QPalette::HighlightedText) : t.focusRing, 1.5));
                painter->drawLine(QPointF(option.rect.left() + insetX + 1.0, option.rect.top() + insetY + 4.0),
                                  QPointF(option.rect.left() + insetX + 1.0, option.rect.bottom() - insetY - 4.0));
            }
        } else {
            // Subtle inset bottom hairline between unselected rows
            painter->setRenderHint(QPainter::Antialiasing, false);
            const qreal y = (std::floor(option.rect.bottom() * dpr) + 0.5) / dpr;
            const qreal leftX = col == 0 ? (option.rect.left() + 12.0) : option.rect.left();
            const qreal rightX = col == 4 ? (option.rect.right() - 12.0) : (option.rect.right() + 1.0);
            painter->setPen(QPen(t.highContrast ? option.palette.color(QPalette::Mid) : t.cardHairline, 1.0));
            painter->drawLine(QPointF(leftX, y), QPointF(rightX, y));
            painter->setRenderHint(QPainter::Antialiasing, true);
        }

        const QColor primaryInk = t.highContrast
                                      ? (selected ? option.palette.color(QPalette::HighlightedText)
                                                  : option.palette.color(QPalette::Text))
                                      : (selected && active ? t.selectionText : t.textPrimary);
        const QColor secondaryInk = t.highContrast
                                        ? primaryInk
                                        : (selected && active ? t.selectionText : t.textSecondary);

        QFont bodyFont = ap::font(ap::Type::Body, option.font);
        bodyFont.setFeature(QFont::Tag("tnum"), 1);
        QFont detailFont = ap::font(ap::Type::Detail, option.font);
        detailFont.setFeature(QFont::Tag("tnum"), 1);
        QFont captionFont = ap::font(ap::Type::Caption, option.font);
        captionFont.setFeature(QFont::Tag("tnum"), 1);

        // 2. Column-specific rich cell painting
        switch (col) {
        case 0: {
            const bool isImage = MediaKind(index.data(JobKindRole).toInt()) == MediaKind::Image;
            const bool isRestore = index.data(JobIsRestoreRole).toBool();
            const ap::Glyph glyph = isRestore ? ap::Glyph::RotateCcw
                                  : isImage   ? ap::Glyph::FileImage
                                              : ap::Glyph::FileVideo;
            const QRectF iconBox(option.rect.left() + 14.0, option.rect.center().y() - 9.0, 18.0, 18.0);
            const QColor iconColor = t.highContrast ? primaryInk : (selected ? t.accent : t.textSecondary);
            ap::paintGlyph(*painter, iconBox, glyph, iconColor);

            const QString name = index.data(Qt::DisplayRole).toString();
            const QString sub = index.data(JobSubtitleRole).toString();
            const bool hasBackup = index.data(JobHasBackupRole).toBool();
            const int rightReserve = hasBackup ? 26 : 8;
            const int textLeft = int(iconBox.right()) + 9;
            const int textW = qMax(0, option.rect.right() - textLeft - rightReserve);

            if (hasBackup && option.rect.width() > 64) {
                const QRectF shieldR(option.rect.right() - 21.0, option.rect.center().y() - 6.5, 13.0, 13.0);
                ap::paintGlyph(*painter, shieldR, ap::Glyph::ShieldCheck,
                               t.highContrast ? primaryInk : t.accent);
            }

            if (selected) bodyFont.setWeight(QFont::DemiBold);
            painter->setFont(bodyFont);
            painter->setPen(primaryInk);
            const QFontMetrics fmBody = painter->fontMetrics();
            const QString elidedName = fmBody.elidedText(name, Qt::ElideMiddle, qMax(0, textW - 2));

            if (sub.isEmpty()) {
                painter->drawText(QRect(textLeft, option.rect.top(), textW, option.rect.height()),
                                  Qt::AlignLeft | Qt::AlignVCenter, elidedName);
            } else {
                const int topH = fmBody.height();
                const int subH = QFontMetrics(captionFont, painter->device()).height();
                const int blockTop = option.rect.top() + qMax(2, (option.rect.height() - (topH + subH + 1)) / 2);
                painter->drawText(QRect(textLeft, blockTop, textW, topH), Qt::AlignLeft | Qt::AlignVCenter, elidedName);

                painter->setFont(captionFont);
                QColor subColor = secondaryInk;
                if (!t.highContrast && selected && active) subColor.setAlpha(200);
                painter->setPen(subColor);
                const QString elidedSub = painter->fontMetrics().elidedText(sub, Qt::ElideMiddle, qMax(0, textW - 2));
                painter->drawText(QRect(textLeft, blockTop + topH + 1, textW, subH),
                                  Qt::AlignLeft | Qt::AlignVCenter, elidedSub);
            }
            break;
        }
        case 1: {
            const qint64 inBytes = index.data(JobInputBytesRole).toLongLong();
            const qint64 outBytes = index.data(JobOutputBytesRole).toLongLong();
            const bool hasAsset = index.data(JobHasAssetRole).toBool() && outBytes >= 0;
            const QRect inner = option.rect.adjusted(6, 0, -10, 0);

            painter->setFont(bodyFont);
            painter->setPen(primaryInk);
            const QString inStr = sizeText(inBytes);

            if (!hasAsset) {
                painter->drawText(inner, Qt::AlignRight | Qt::AlignVCenter, inStr);
            } else {
                const int topH = painter->fontMetrics().height();
                const int subH = QFontMetrics(captionFont, painter->device()).height();
                const int blockTop = option.rect.top() + qMax(2, (option.rect.height() - (topH + subH + 1)) / 2);

                painter->drawText(QRect(inner.left(), blockTop, inner.width(), topH),
                                  Qt::AlignRight | Qt::AlignVCenter, inStr);

                const double pct = inBytes > 0 ? (1.0 - double(outBytes) / double(inBytes)) * 100.0 : 0.0;
                const QString outStr = pct >= 0.05
                    ? QStringLiteral("→ %1 (-%2%)").arg(sizeText(outBytes)).arg(pct, 0, 'f', 0)
                    : QStringLiteral("→ %1").arg(sizeText(outBytes));
                painter->setFont(captionFont);
                painter->setPen(t.highContrast ? primaryInk : (pct >= 0.05 ? t.successInk : secondaryInk));
                const QString elidedOut = painter->fontMetrics().elidedText(outStr, Qt::ElideLeft, qMax(0, inner.width() - 2));
                painter->drawText(QRect(inner.left(), blockTop + topH + 1, inner.width(), subH),
                                  Qt::AlignRight | Qt::AlignVCenter, elidedOut);
            }
            break;
        }
        case 2: {
            const auto mode = OutputMode(index.data(JobOutputModeRole).toInt());
            const bool isRestore = index.data(JobIsRestoreRole).toBool();
            const QString label = index.data(Qt::DisplayRole).toString();

            const ap::Glyph glyph = isRestore                    ? ap::Glyph::RotateCcw
                                  : mode == OutputMode::Computer ? ap::Glyph::Download
                                  : mode == OutputMode::PhoneCopy ? ap::Glyph::Copy
                                                                 : ap::Glyph::ArrowRightLeft;
            const QColor glyphColor = t.highContrast
                                          ? primaryInk
                                          : (!isRestore && mode == OutputMode::PhoneReplace ? t.warningInk : secondaryInk);

            const QRectF iconR(option.rect.left() + 8.0, option.rect.center().y() - 6.5, 13.0, 13.0);
            ap::paintGlyph(*painter, iconR, glyph, glyphColor);

            painter->setFont(detailFont);
            painter->setPen(primaryInk);
            const int textLeft = int(iconR.right()) + 6;
            const int textW = qMax(0, option.rect.right() - textLeft - 8);
            const QString elided = painter->fontMetrics().elidedText(label, Qt::ElideMiddle, qMax(0, textW - 2));
            painter->drawText(QRect(textLeft, option.rect.top(), textW, option.rect.height()),
                              Qt::AlignLeft | Qt::AlignVCenter, elided);
            break;
        }
        case 3: {
            const auto state = State(index.data(JobStateRole).toInt());
            const auto stRole = statusForState(state);
            const auto stCol = ap::statusColors(stRole);
            const QString text = index.data(Qt::DisplayRole).toString();

            painter->setFont(captionFont);
            const QFontMetrics fm = painter->fontMetrics();
            const int maxPillW = qMax(24, option.rect.width() - 12);
            const QString elided = fm.elidedText(text, Qt::ElideRight, qMax(8, maxPillW - 28));
            const int pillW = qMin(maxPillW, 9 + 6 + 6 + fm.horizontalAdvance(elided) + 11);
            const qreal pillH = 22.0;
            const QRectF pill(option.rect.left() + 6.0, option.rect.center().y() - pillH * 0.5, pillW, pillH);

            if (t.highContrast) {
                painter->setPen(QPen(primaryInk, 1.0));
                painter->setBrush(Qt::NoBrush);
            } else {
                QColor border = stCol.ink;
                border.setAlpha(t.dark ? 68 : 42);
                painter->setPen(QPen(border, 1.0));
                painter->setBrush(stCol.surface);
            }
            painter->drawRoundedRect(pill, pillH * 0.5, pillH * 0.5);

            const QPointF dotC(pill.left() + 10.0, pill.center().y());
            painter->setPen(Qt::NoPen);
            painter->setBrush(t.highContrast ? primaryInk : stCol.ink);
            painter->drawEllipse(dotC, 2.8, 2.8);

            painter->setPen(t.highContrast ? primaryInk : stCol.ink);
            painter->drawText(QRectF(dotC.x() + 6.5, pill.top(), pill.right() - dotC.x() - 12.0, pill.height()),
                              Qt::AlignLeft | Qt::AlignVCenter, elided);
            break;
        }
        case 4: {
            const QString detail = index.data(Qt::DisplayRole).toString();
            const QRect inner = option.rect.adjusted(8, 0, -14, 0);
            painter->setFont(detailFont);
            painter->setPen(secondaryInk);
            const QString elided = painter->fontMetrics().elidedText(detail, Qt::ElideRight, qMax(0, inner.width() - 2));
            painter->drawText(inner, Qt::AlignLeft | Qt::AlignVCenter, elided);
            break;
        }
        default:
            break;
        }

        painter->restore();
    }

private:
    int hoveredRow_ = -1;
};

Window::Window(Queue &q, QWidget *parent, QString proj, QString prefs, std::optional<media::Tools> tools, bool writes)
    : QDialog(parent), queue(q), reviewTools(std::move(tools)), phoneWritesAvailable(writes),
      project(std::move(proj)), preferences(std::move(prefs)), defaultBackup(writes), reviewPlayer(new QProcess(this)) {
    previewPool.setMaxThreadCount(1);
    reviewPlayer->setStandardInputFile(QProcess::nullDevice());
    reviewPlayer->setStandardOutputFile(QProcess::nullDevice());
    reviewPlayer->setStandardErrorFile(QProcess::nullDevice());
    reviewPlayer->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
    connect(reviewPlayer, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (stoppingReviewPlayer) return;
        reviewPlayerJobId.clear();
        notice(u"无法启动视频预览播放器：%1"_s.arg(reviewPlayer->errorString()), ap::Status::Danger);
    });
    connect(reviewPlayer, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        reviewPlayerJobId.clear();
        if (!stoppingReviewPlayer && (status != QProcess::NormalExit || code != 0))
            notice(u"视频预览播放器异常退出（代码 %1）"_s.arg(code), ap::Status::Warning);
    });

    setObjectName(u"queueWindow"_s);
    setWindowTitle(u"压缩队列"_s);
    setMinimumSize(880, 620);
    resize(980, 650);
    loadPreferences();
    if (defaultFolder.isEmpty() || !writableLocalDirectory(defaultFolder)) {
        const auto fallback = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        defaultFolder = writableLocalDirectory(fallback) ? fallback : queue.workspace();
    }

    // 1. Integrated 46px SecondaryWindow Chrome (top-left title, centered 3-segment tabs, top-right ─ □ ×)
    ap::WindowChrome::Options chromeOpts;
    chromeOpts.kind = ap::WindowChrome::Kind::SecondaryWindow;
    chromeOpts.showIcon = true;
    chromeOpts.showTitle = true;
    chromeOpts.minimizable = true;
    chromeOpts.maximizable = true;
    chrome = ap::WindowChrome::attach(this, chromeOpts);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    if (chrome) chrome->insertIntoLayout(root);

    views = new QTabBar(this);
    views->setObjectName(u"queueViews"_s);
    views->addTab(u"待开始"_s);
    views->addTab(u"执行中"_s);
    views->addTab(phoneWritesAvailable ? u"历史与备份"_s : u"保存历史"_s);
    ap::setSegmentedTabs(*views);
    ap::setTabularNumbers(*views);
    views->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);

    summary = new QLabel(this);
    summary->setTextFormat(Qt::PlainText);
    ap::setType(*summary, ap::Type::Caption);
    ap::setTabularNumbers(*summary);
    summary->setContentsMargins(8, 3, 8, 3);

    clearDraftsBtn = new QPushButton(u"清空待开始"_s, this);
    clearDraftsBtn->setObjectName(u"queueClearDrafts"_s);
    clearDraftsBtn->setAutoDefault(false);
    clearDraftsBtn->setIconSize(QSize(14, 14));
    clearDraftsBtn->setIcon(ap::icon(ap::Glyph::Trash2));
    ap::setButton(*clearDraftsBtn, ap::Button::Quiet);
    clearDraftsBtn->setProperty("psCompact", true);
    clearDraftsBtn->setMinimumHeight(ap::metric::compactControl);

    if (chrome && chrome->contentLayout()) {
        auto *tb = chrome->contentLayout();
        tb->addStretch(1);
        tb->addWidget(views, 0, Qt::AlignVCenter);
        tb->addStretch(1);
        tb->addWidget(summary, 0, Qt::AlignVCenter);
        tb->addWidget(clearDraftsBtn, 0, Qt::AlignVCenter);
        chrome->titleBar()->setVisible(true);
    }

    // 2. 38px Real-Time Transfer & Review Strip
    auto *tStrip = new SurfaceBar(SurfaceBar::Kind::TransferStrip, this);
    tStrip->setFixedHeight(38);
    transferStrip = tStrip;
    auto *barRow = new QHBoxLayout(tStrip);
    barRow->setContentsMargins(ap::space::section, 0, ap::space::section, 0);
    barRow->setSpacing(10);

    transferDot = new ap::StatusDot(ap::Status::Neutral, tStrip);
    auto *transferLbl = new ap::ElidedLabel(u"队列空闲"_s, Qt::ElideRight, tStrip);
    ap::setType(*transferLbl, ap::Type::Detail);
    ap::setTabularNumbers(*transferLbl);
    transfer = transferLbl;

    progress = new QProgressBar(tStrip);
    ap::setInlineProgress(*progress, 168);
    progress->setVisible(false);

    reviewBatch = new QCheckBox(u"写回手机前逐项预览确认"_s, tStrip);
    reviewBatch->setObjectName(u"queueReviewBatch"_s);
    ap::setToggleSwitch(*reviewBatch);

    barRow->addWidget(transferDot, 0, Qt::AlignVCenter);
    barRow->addWidget(transfer, 1, Qt::AlignVCenter);
    barRow->addWidget(progress, 0, Qt::AlignVCenter);
    barRow->addWidget(reviewBatch, 0, Qt::AlignVCenter);
    root->addWidget(tStrip);

    // 3. Activity Monitor-inspired Queue Table
    model = new JobTable(queue, this);
    delegate = new QueueTableDelegate(this);
    table = new QTableView(this);
    table->setObjectName(u"queueTable"_s);
    table->setModel(model);
    table->setItemDelegate(delegate);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(false);
    table->setShowGrid(false);
    table->setFrameShape(QFrame::NoFrame);
    table->setWordWrap(false);
    table->setMouseTracking(true);
    table->viewport()->setMouseTracking(true);
    table->viewport()->installEventFilter(this);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->setContextMenuPolicy(Qt::CustomContextMenu);
    table->verticalHeader()->hide();
    table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    const int rowH = qMax(42, QFontMetrics(table->font()).height() * 2 + 12);
    table->verticalHeader()->setDefaultSectionSize(rowH);
    table->horizontalHeader()->setHighlightSections(false);
    table->horizontalHeader()->setStretchLastSection(true);
    table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    table->setColumnWidth(0, 250);
    table->setColumnWidth(1, 126);
    table->setColumnWidth(2, 164);
    table->setColumnWidth(3, 112);
    root->addWidget(table, 1);

    // 4. Lower Panel: Grouped Details Card + Logically Grouped Action Bar
    auto *lowerHost = new QWidget(this);
    auto *lowerLay = new QVBoxLayout(lowerHost);
    lowerLay->setContentsMargins(ap::space::section, ap::space::related, ap::space::section, ap::space::related);
    lowerLay->setSpacing(10);

    auto *detailCardWidget = new ap::SettingsCard({}, lowerHost);
    detailCardWidget->setRowPadding(14, 8);

    auto *headerLeft = new QWidget(detailCardWidget);
    auto *headerLeftLay = new QHBoxLayout(headerLeft);
    headerLeftLay->setContentsMargins(0, 0, 0, 0);
    headerLeftLay->setSpacing(8);

    auto *selTitleLbl = new ap::ElidedLabel(u"未选择任务"_s, Qt::ElideMiddle, headerLeft);
    ap::setType(*selTitleLbl, ap::Type::Section);
    selectedTitle = selTitleLbl;

    auto *selSubLbl = new ap::ElidedLabel({}, Qt::ElideRight, headerLeft);
    ap::setType(*selSubLbl, ap::Type::Detail);
    ap::setTabularNumbers(*selSubLbl);
    selSubLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    selSubLbl->hide();
    detailSubtitle = selSubLbl;

    headerLeftLay->addWidget(selectedTitle, 1);
    headerLeftLay->addWidget(detailSubtitle, 0);

    auto *headerRight = new QWidget(detailCardWidget);
    auto *headerRightLay = new QHBoxLayout(headerRight);
    headerRightLay->setContentsMargins(0, 0, 0, 0);
    headerRightLay->setSpacing(6);

    copyPathBtn = new QPushButton(u"复制路径"_s, headerRight);
    copyPathBtn->setObjectName(u"queueCopyPath"_s);
    copyPathBtn->setAutoDefault(false);
    copyPathBtn->setIcon(ap::icon(ap::Glyph::Copy));
    copyPathBtn->setIconSize(QSize(13, 13));
    ap::setButton(*copyPathBtn, ap::Button::Quiet);
    copyPathBtn->setProperty("psCompact", true);
    copyPathBtn->setMinimumHeight(ap::metric::compactControl);
    copyPathBtn->setVisible(false);

    selectedBadge = new ap::StatusBadge({}, ap::Status::Neutral, headerRight);
    selectedBadge->hide();

    // Preserved private QLabel synced with selectedBadge for full TestAccess compatibility.
    selectedState = new QLabel(headerRight);
    selectedState->setTextFormat(Qt::PlainText);
    selectedState->hide();

    headerRightLay->addWidget(copyPathBtn, 0, Qt::AlignVCenter);
    headerRightLay->addWidget(selectedBadge, 0, Qt::AlignVCenter);
    detailCardWidget->addRow(headerLeft, headerRight);

    details = new QPlainTextEdit(detailCardWidget);
    details->setObjectName(u"queueDetails"_s);
    details->setReadOnly(true);
    details->setMinimumHeight(72);
    details->setMaximumHeight(98);
    QFont detailEditFont = ap::font(ap::Type::Detail, details->font());
    detailEditFont.setFeature(QFont::Tag("tnum"), 1);
    details->setFont(detailEditFont);
    details->document()->setDocumentMargin(2);
    detailCardWidget->addFullRow(details);
    lowerLay->addWidget(detailCardWidget);

    auto *actions = new QHBoxLayout;
    actions->setContentsMargins(0, 0, 0, 0);
    actions->setSpacing(6);
    auto mkBtn = [&](const QString &text, const char *id, ap::Button role, ap::Glyph glyph) {
        auto *b = new QPushButton(text, lowerHost);
        b->setObjectName(QString::fromLatin1(id));
        b->setAutoDefault(false);
        b->setIconSize(QSize(14, 14));
        b->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
        ap::setButton(*b, role);
        b->setIcon(iconForRole(glyph, role));
        return b;
    };

    startBtn = mkBtn(u"开始任务"_s, "queueStart", ap::Button::Primary, ap::Glyph::Play);
    approveBtn = mkBtn(u"批准写回"_s, "queueApprove", ap::Button::Secondary, ap::Glyph::Check);
    previewBtn = mkBtn(u"预览"_s, "queuePreview", ap::Button::Secondary, ap::Glyph::Eye);
    reportBtn = mkBtn(u"查看报告"_s, "queueReport", ap::Button::Secondary, ap::Glyph::FileText);
    saveInsteadBtn = mkBtn(u"改存电脑"_s, "queueSaveInstead", ap::Button::Secondary, ap::Glyph::Download);
    retryBtn = mkBtn(u"重试"_s, "queueRetry", ap::Button::Secondary, ap::Glyph::RotateCcw);
    backupBtn = mkBtn(u"备份管理"_s, "queueBackup", ap::Button::Secondary, ap::Glyph::ShieldCheck);
    cancelBtn = mkBtn(u"取消"_s, "queueCancel", ap::Button::Danger, ap::Glyph::Trash2);

    actions->addWidget(startBtn);
    actions->addWidget(new VHairline(18, lowerHost), 0, Qt::AlignVCenter);
    actions->addWidget(approveBtn);
    actions->addWidget(previewBtn);
    actions->addWidget(reportBtn);
    actions->addWidget(saveInsteadBtn);
    actions->addWidget(retryBtn);
    actions->addWidget(backupBtn);
    actions->addStretch(1);
    actions->addWidget(cancelBtn);
    lowerLay->addLayout(actions);
    root->addWidget(lowerHost);

    // 5. 28px Bottom Window Status Bar
    auto *sBar = new SurfaceBar(SurfaceBar::Kind::StatusBar, this);
    sBar->setFixedHeight(ap::metric::statusBarSecondary);
    statusBar = sBar;
    auto *statusRow = new QHBoxLayout(sBar);
    statusRow->setContentsMargins(ap::space::section, 0, ap::space::section, 0);
    statusRow->setSpacing(6);

    auto *sIcon = new GlyphWidget(ap::Glyph::Info, 13, sBar);
    sIcon->set(ap::Glyph::Info, ap::Status::Neutral);
    statusIcon = sIcon;

    auto *msgLbl = new ap::ElidedLabel({}, Qt::ElideRight, sBar);
    msgLbl->setObjectName(u"queueMessage"_s);
    ap::setType(*msgLbl, ap::Type::Detail);
    ap::setTabularNumbers(*msgLbl);
    message = msgLbl;

    statusRow->addWidget(statusIcon, 0, Qt::AlignVCenter);
    statusRow->addWidget(message, 1, Qt::AlignVCenter);
    root->addWidget(sBar);

    // Signals & Interactions
    connect(copyPathBtn, &QPushButton::clicked, this, [this] {
        if (selectedSourcePath.isEmpty()) return;
        if (auto *cb = QGuiApplication::clipboard()) cb->setText(selectedSourcePath);
        ap::ToastChip::showNear(copyPathBtn, u"已复制路径"_s, ap::Status::Success, 1400);
    });
    connect(table, &QWidget::customContextMenuRequested, this, &Window::showContextMenu);
    connect(views, &QTabBar::currentChanged, this, [this](int idx) {
        model->setTab(idx);
        if (delegate) delegate->setHoveredRow(-1);
        refreshControls();
        selectChanged();
    });
    connect(table->selectionModel(), &QItemSelectionModel::selectionChanged, this, &Window::selectChanged);
    connect(&queue, &Queue::changed, this, &Window::changed);
    connect(&queue, &Queue::advanced, this, &Window::tick);
    connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, this, &Window::applyTheme);

    connect(clearDraftsBtn, &QPushButton::clicked, this, [this] { applyResult(queue.clearDrafts()); });
    connect(startBtn, &QPushButton::clicked, this, [this] {
        if (queue.busy()) { queue.pause(); notice(u"已暂停队列"_s, ap::Status::Warning); return; }
        stopReviewPlayer();
        applyResult(views->currentIndex() == Drafts && queue.draftCount() > 0 ? queue.startBatch(reviewBatch->isChecked()) : queue.resume());
    });
    connect(approveBtn, &QPushButton::clicked, this, [this] {
        const auto *j = selected(); if (!j) return;
        const auto id = j->id;
        stopReviewPlayer(id);
        applyResult(queue.approve(id));
    });
    connect(saveInsteadBtn, &QPushButton::clicked, this, [this] {
        const auto *j = selected(); if (!j) return;
        const auto id = j->id;
        const auto ext = j->isImage() ? imageExtension(*j) : u".mp4"_s;
        const auto suggestion = QDir(defaultFolder).filePath(safeLeafWithExt(jobName(*j), u"media"_s, ext));
        const QPointer<Window> self(this);
        const auto path = pickFile(suggestion, u"改存到电脑"_s);
        if (!self || path.isEmpty()) return;
        stopReviewPlayer(id);
        applyResult(queue.saveInstead(id, path));
    });
    connect(previewBtn, &QPushButton::clicked, this, &Window::previewSelected);
    connect(reportBtn, &QPushButton::clicked, this, &Window::showReport);
    connect(retryBtn, &QPushButton::clicked, this, [this] {
        const auto *j = selected(); if (!j) return;
        if (j->draft) { editDraftPreset(); return; }
        const auto id = j->id;
        const auto name = jobName(*j);
        const bool rollback = queue.canRequestMtpRollback(*j);
        const bool failedComputer = j->state == State::Failed && j->mode == OutputMode::Computer;
        const bool isRestore = j->restore();
        const auto existingTarget = j->target;
        const bool canReuseTarget = failedComputer && queue.targetIssue(*j, existingTarget).isEmpty();
        const auto dot = name.lastIndexOf(u'.');
        const auto srcExt = dot > 0 ? name.mid(dot) : QString{};
        const auto ext = isRestore ? srcExt : (j->isImage() ? imageExtension(*j) : u".mp4"_s);
        const QPointer<Window> self(this);

        if (rollback) {
            const bool isRestoring = j->mtpCheckpoint &&
                (j->mtpCheckpoint->kind == MtpCheckpointKind::RestoringCandidate ||
                 j->mtpCheckpoint->kind == MtpCheckpointKind::RestoringPartial);
            if (isRestoring) {
                if (phoneshrink::confirm(this, u"继续恢复手机原件"_s,
                        u"「%1」正在恢复手机原件且上次中断，是否继续完成恢复？"_s.arg(name),
                        u"继续恢复手机原件"_s, ap::Button::Danger)) {
                    if (!self) return;
                    stopReviewPlayer(id);
                    applyResult(queue.retry(id));
                }
                return;
            }
            QPointer<QMessageBox> box(new QMessageBox(this));
            const auto boxGuard = qScopeGuard([box] { if (box) delete box; });
            configureChoiceBox(*box, QMessageBox::Warning, u"处理中断的文件传输写回"_s,
                               u"「%1」的手机原位替换上次中断，请选择操作："_s.arg(name));
            auto *contBtn = box->addButton(u"继续写回"_s, QMessageBox::AcceptRole);
            auto *rbBtn = box->addButton(u"恢复手机原件"_s, QMessageBox::DestructiveRole);
            auto *cancelB = box->addButton(u"取消"_s, QMessageBox::RejectRole);
            ap::setButton(*contBtn, ap::Button::Primary);
            contBtn->setAutoDefault(false);
            contBtn->setDefault(false);
            ap::setDangerConfirmation(*box, *rbBtn, *cancelB);
            box->exec();
            if (!self || !box) return;
            const auto *clicked = box->clickedButton();
            if (clicked == contBtn) {
                stopReviewPlayer(id);
                applyResult(queue.retry(id));
            } else if (clicked == rbBtn) {
                stopReviewPlayer(id);
                applyResult(queue.requestMtpRollback(id));
            }
            return;
        }
        if (failedComputer) {
            bool chooseNewPath = !canReuseTarget;
            if (canReuseTarget) {
                QPointer<QMessageBox> box(new QMessageBox(this));
                const auto boxGuard = qScopeGuard([box] { if (box) delete box; });
                configureChoiceBox(*box, QMessageBox::Question,
                                   isRestore ? u"重试还原原件"_s : u"重试保存到电脑"_s,
                                   u"「%1」上次保存失败，是否使用原路径重试或选择新的保存位置？"_s.arg(name));
                auto *sameBtn = box->addButton(u"原路径重试"_s, QMessageBox::AcceptRole);
                auto *pickBtn = box->addButton(u"选择新路径…"_s, QMessageBox::ActionRole);
                auto *cancelB = box->addButton(u"取消"_s, QMessageBox::RejectRole);
                ap::setButton(*sameBtn, ap::Button::Primary);
                ap::setButton(*pickBtn, ap::Button::Secondary);
                ap::setButton(*cancelB, ap::Button::Secondary);
                box->setDefaultButton(sameBtn);
                box->setEscapeButton(cancelB);
                box->exec();
                if (!self || !box) return;
                const auto *clicked = box->clickedButton();
                if (clicked != sameBtn && clicked != pickBtn) return;
                chooseNewPath = (clicked == pickBtn);
            }
            if (chooseNewPath) {
                const auto fallbackDir = !existingTarget.isEmpty() && writableLocalDirectory(QFileInfo(existingTarget).absolutePath())
                    ? QFileInfo(existingTarget).absolutePath() : defaultFolder;
                QString leaf;
                if (isRestore) {
                    leaf = backupRestoreName(fallbackDir, name);
                    if (leaf.isEmpty()) leaf = srcExt.isEmpty() ? u"restored"_s : (u"restored"_s + srcExt);
                } else {
                    leaf = safeLeafWithExt(name, u"media"_s, ext);
                }
                const auto path = pickFile(QDir(fallbackDir).filePath(leaf), isRestore ? u"选择原件还原位置"_s : u"选择新保存位置"_s);
                if (!self || path.isEmpty()) return;
                stopReviewPlayer(id);
                applyResult(queue.retry(id, path));
                return;
            }
        }
        stopReviewPlayer(id);
        applyResult(queue.retry(id));
    });
    connect(backupBtn, &QPushButton::clicked, this, [this] {
        const auto *j = selected(); if (!j || !j->hasLocalBackup()) return;
        const auto id = j->id;
        const auto name = jobName(*j);
        const auto bytes = j->backup.bytes;
        const QPointer<Window> self(this);
        QPointer<QMessageBox> box(new QMessageBox(this));
        const auto boxGuard = qScopeGuard([box] { if (box) delete box; });
        configureChoiceBox(*box, QMessageBox::Question, u"本地原件备份"_s,
                           u"该任务保留了电脑端原件备份（%1）。请选择操作："_s.arg(sizeText(bytes)));
        auto *restoreB = box->addButton(u"还原到电脑…"_s, QMessageBox::AcceptRole);
        auto *removeB = box->addButton(u"删除本地备份"_s, QMessageBox::DestructiveRole);
        auto *cancelB = box->addButton(u"取消"_s, QMessageBox::RejectRole);
        ap::setButton(*restoreB, ap::Button::Primary);
        restoreB->setAutoDefault(false);
        restoreB->setDefault(false);
        ap::setDangerConfirmation(*box, *removeB, *cancelB);
        box->exec();
        if (!self || !box) return;
        const auto *clicked = box->clickedButton();
        if (clicked == restoreB) {
            const auto restoreName = backupRestoreName(defaultFolder, name);
            const auto dot = name.lastIndexOf(u'.');
            const auto srcExt = dot > 0 ? name.mid(dot) : QString{};
            const auto fallbackName = srcExt.isEmpty() ? u"restored"_s : (u"restored"_s + srcExt);
            const auto path = pickFile(QDir(defaultFolder).filePath(restoreName.isEmpty() ? fallbackName : restoreName), u"选择原件还原位置"_s);
            if (!self || path.isEmpty()) return;
            stopReviewPlayer(id);
            applyResult(queue.restoreBackup(id, path));
        } else if (clicked == removeB) {
            if (phoneshrink::confirm(this, u"确认删除原件备份"_s,
                    u"确定要永久删除「%1」的电脑端原件备份（%2）吗？\n删除后将无法通过本程序恢复原文件。"_s.arg(name, sizeText(bytes)),
                    u"确认删除"_s, ap::Button::Danger)) {
                if (!self) return;
                stopReviewPlayer(id);
                applyResult(queue.removeBackup(id));
            }
        }
    });
    connect(cancelBtn, &QPushButton::clicked, this, [this] {
        const auto *j = selected(); if (!j) return;
        const auto id = j->id;
        const auto name = jobName(*j);
        const bool isFinal = j->final();
        const bool canCan = queue.canCancel(*j);
        const bool canDisc = queue.canDiscardCache(*j);
        const bool hasBkp = j->hasLocalBackup();
        const qint64 bkpBytes = j->backup.bytes;
        stopReviewPlayer(id);
        if (!isFinal && canCan) { applyResult(queue.cancel(id)); return; }
        if (canDisc) { applyResult(queue.discardCache(id)); return; }
        if (isFinal) {
            if (hasBkp) {
                const QPointer<Window> self(this);
                if (phoneshrink::confirm(this, u"该记录保留有电脑原件备份"_s,
                        u"「%1」仍保留电脑端原件备份（%2）。\n若需保留原件备份，请点击“取消”并在“备份管理”中操作；\n确定要同时永久删除该记录和本地原件备份吗？"_s.arg(name, sizeText(bkpBytes)),
                        u"删除记录与备份"_s, ap::Button::Danger)) {
                    if (!self) return;
                    applyResult(queue.removeJob(id, true));
                }
            } else {
                applyResult(queue.removeJob(id));
            }
        }
    });

    applyTheme();
    changed();
}

Window::~Window() { cancelImagePreview(); previewPool.waitForDone(); stopReviewPlayer(); }

bool Window::eventFilter(QObject *watched, QEvent *event) {
    if (table && watched == table->viewport() && delegate) {
        if (event->type() == QEvent::MouseMove) {
            const auto *me = static_cast<QMouseEvent *>(event);
            const int row = table->indexAt(me->position().toPoint()).row();
            if (row != delegate->hoveredRow()) {
                delegate->setHoveredRow(row);
                table->viewport()->update();
            }
        } else if (event->type() == QEvent::Leave) {
            if (delegate->hoveredRow() != -1) {
                delegate->setHoveredRow(-1);
                table->viewport()->update();
            }
        }
    }
    return QDialog::eventFilter(watched, event);
}

void Window::applyTheme() {
    const auto &t = ap::tokens();
    if (table) {
        if (ap::usesSystemPalette()) {
            table->setStyleSheet({});
        } else {
            table->setStyleSheet(QStringLiteral(
                "QTableView { background-color: %1; border: none; outline: none; } "
                "QTableView::item { padding: 0px; }").arg(t.contentBg.name()));
        }
        table->viewport()->update();
        if (table->horizontalHeader()) table->horizontalHeader()->update();
    }
    applyTextEditTheme(details, true);

    if (summary) {
        const bool hasErr = !queue.error().isEmpty();
        if (ap::usesSystemPalette()) {
            summary->setStyleSheet({});
            ap::setStatus(*summary, hasErr ? ap::Status::Danger : ap::Status::Neutral);
        } else {
            const auto st = ap::statusColors(hasErr ? ap::Status::Danger : ap::Status::Neutral);
            summary->setAutoFillBackground(false);
            summary->setStyleSheet(QStringLiteral(
                "QLabel { background-color: %1; color: %2; border-radius: 9px; padding: 2px 9px; }")
                .arg(st.surface.name(), st.ink.name()));
        }
    }
    if (startBtn) startBtn->setIcon(iconForRole(queue.busy() ? ap::Glyph::Pause : ap::Glyph::Play, ap::Button::Primary));
    if (approveBtn) {
        const bool primaryApprove = approveBtn->property("psButton").toString() == u"primary"_s;
        approveBtn->setIcon(iconForRole(ap::Glyph::Check, primaryApprove ? ap::Button::Primary : ap::Button::Secondary));
    }
    if (cancelBtn) {
        const auto *j = selected();
        const bool isCancelIcon = j && !j->final() && queue.canCancel(*j) && !j->draft;
        cancelBtn->setIcon(iconForRole(isCancelIcon ? ap::Glyph::X : ap::Glyph::Trash2, ap::Button::Danger));
    }
    if (transferStrip) transferStrip->update();
    if (statusBar) statusBar->update();
    if (auto *gi = static_cast<GlyphWidget *>(statusIcon)) {
        const ap::Glyph g = messageStatus == ap::Status::Success ? ap::Glyph::CheckCircle
                          : messageStatus == ap::Status::Warning ? ap::Glyph::Warning
                          : messageStatus == ap::Status::Danger  ? ap::Glyph::AlertCircle
                                                                 : ap::Glyph::Info;
        gi->set(g, messageStatus);
    }
    ap::syncNativeWindowTheme(*this);
    update();
}

void Window::showContextMenu(const QPoint &pos) {
    const QModelIndex idx = table->indexAt(pos);
    if (idx.isValid()) table->selectRow(idx.row());
    const auto *j = selected();
    if (!j) return;

    QMenu menu(this);
    auto addActionFor = [&](QPushButton *btn, ap::Glyph glyph) {
        if (!btn || !btn->isEnabled()) return;
        QAction *act = menu.addAction(ap::icon(glyph), btn->text());
        connect(act, &QAction::triggered, btn, &QPushButton::click);
    };

    if (approveBtn->isEnabled()) addActionFor(approveBtn, ap::Glyph::Check);
    if (previewBtn->isEnabled()) addActionFor(previewBtn, ap::Glyph::Eye);
    if (reportBtn->isEnabled()) addActionFor(reportBtn, ap::Glyph::FileText);
    if (saveInsteadBtn->isEnabled()) addActionFor(saveInsteadBtn, ap::Glyph::Download);
    if (retryBtn->isEnabled()) addActionFor(retryBtn, j->draft ? ap::Glyph::Sliders : ap::Glyph::RotateCcw);
    if (backupBtn->isEnabled()) addActionFor(backupBtn, ap::Glyph::ShieldCheck);

    if (!selectedSourcePath.isEmpty()) {
        if (!menu.isEmpty()) menu.addSeparator();
        QAction *copyAct = menu.addAction(ap::icon(ap::Glyph::Copy), u"复制原路径"_s);
        const QString pathCopy = selectedSourcePath;
        connect(copyAct, &QAction::triggered, this, [this, pathCopy] {
            if (auto *cb = QGuiApplication::clipboard()) cb->setText(pathCopy);
            notice(u"已复制原文件路径"_s, ap::Status::Success);
        });
    }
    if (cancelBtn->isEnabled()) {
        if (!menu.isEmpty()) menu.addSeparator();
        addActionFor(cancelBtn, !j->final() && !j->draft ? ap::Glyph::X : ap::Glyph::Trash2);
    }
    if (!menu.isEmpty()) menu.exec(table->viewport()->mapToGlobal(pos));
}

void Window::present() { show(); raise(); activateWindow(); }

void Window::showQueue() {
    bool hasExecution = queue.hasBatchWork() || queue.busy();
    if (!hasExecution)
        for (const auto &j : queue.jobs()) if (!j.draft && !j.final()) { hasExecution = true; break; }
    views->setCurrentIndex(hasExecution ? Execution : Drafts);
    model->setTab(views->currentIndex());
    refreshControls();
    selectChanged();
    present();
}

void Window::showHistory() {
    views->setCurrentIndex(History);
    model->setTab(History);
    refreshControls();
    selectChanged();
    present();
}

void Window::showResult(const QString &id, bool inExecution) {
    shownJobId = id;
    if (inExecution) views->setCurrentIndex(Execution);
    else for (const auto &j : queue.jobs()) if (j.id == id) { views->setCurrentIndex(j.draft ? Drafts : j.final() ? History : Execution); break; }
    model->setTab(views->currentIndex());
    if (const int row = model->rowOf(id); row >= 0) table->selectRow(row);
    refreshControls();
    selectChanged();
    present();
}

void Window::applyResult(const ActionResult &r) {
    if (!r.message.isEmpty()) {
        const auto st = r.ok()                             ? ap::Status::Success
                      : r.code == ActionCode::Blocked      ? ap::Status::Warning
                      : r.code == ActionCode::Rejected     ? ap::Status::Danger
                                                           : ap::Status::Neutral;
        notice(r.message, st);
    }
    if (!r.focusId.isEmpty()) shownJobId = r.focusId;
    if (r.code == ActionCode::Started) views->setCurrentIndex(Execution);
    else if (r.code == ActionCode::Queued) views->setCurrentIndex(Drafts);
    changed();
}

void Window::submitVideos(const QList<SourceItem> &items, const media::Settings &settings, OutputMode mode,
                          bool keep, const std::function<bool()> &fresh, const VideoReviews *reviews, const QList<ExportIssue> &issues) {
    const QPointer<Window> self(this);
    if (fresh && !fresh()) {
        phoneshrink::showMessage(this, QMessageBox::Information, u"未加入队列"_s, u"视频库或设备已变化，请重新选择。"_s);
        return;
    }
    const bool effKeep = phoneWritesAvailable && keep;
    QString exportDir = defaultFolder;
    auto res = queue.enqueueVideos(items, settings, exportDir, mode, effKeep, {}, issues, reviews);
    while (res.code == ActionCode::NeedsConflictChoice && res.exportChoices) {
        ExportChoices choices = *res.exportChoices;
        QPointer<QDialog> dlg(new QDialog(this));
        const auto dlgGuard = qScopeGuard([dlg] { if (dlg) delete dlg; });
        dlg->setObjectName(u"videoExportChoices"_s);
        dlg->resize(640, 460);
        dlg->setMinimumSize(520, 380);
        auto shell = buildDialogShell(dlg, u"确认待加入视频"_s);

        auto *banner = new ap::CalloutBanner({}, ap::Status::Warning, dlg);
        banner->label()->setObjectName(u"videoExportChoiceSummary"_s);
        ap::setTabularNumbers(*banner->label());
        auto *eligBadge = new ap::StatusBadge({}, ap::Status::Success, banner);
        banner->setTrailingWidget(eligBadge);
        shell.body->addWidget(banner);

        ap::ElidedLabel *dirLbl = nullptr;
        QPushButton *chooseDir = nullptr;
        if (mode == OutputMode::Computer) {
            auto *dirCard = new ap::SettingsCard(u"导出位置"_s, dlg);
            dirCard->setRowPadding(14, 8);
            dirLbl = new ap::ElidedLabel(QDir::toNativeSeparators(exportDir), Qt::ElideMiddle, dirCard);
            ap::setType(*dirLbl, ap::Type::Detail);
            chooseDir = new QPushButton(u"更换导出目录…"_s, dirCard);
            chooseDir->setObjectName(u"chooseVideoExportDirectory"_s);
            chooseDir->setAutoDefault(false);
            chooseDir->setIcon(ap::icon(ap::Glyph::FolderOpen));
            chooseDir->setIconSize(QSize(14, 14));
            ap::setButton(*chooseDir, ap::Button::Secondary);
            dirCard->addRow(dirLbl, chooseDir);
            shell.body->addWidget(dirCard);
        }

        auto *detailHdr = new QLabel(u"变更与冲突明细"_s, dlg);
        detailHdr->setTextFormat(Qt::PlainText);
        ap::setType(*detailHdr, ap::Type::Detail);
        QFont dhf = detailHdr->font();
        dhf.setWeight(QFont::DemiBold);
        detailHdr->setFont(dhf);
        shell.body->addWidget(detailHdr);

        auto *text = new QPlainTextEdit(dlg);
        text->setObjectName(u"videoTrackReview"_s);
        text->setReadOnly(true);
        text->setFont(ap::monoFont(12));
        applyTextEditTheme(text, false);
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, text, [text] { applyTextEditTheme(text, false); });
        shell.body->addWidget(text, 1);

        shell.body->addWidget(phoneshrink::makeHairline(dlg));
        auto *addB = new QPushButton(u"加入可处理项"_s, dlg);
        addB->setObjectName(u"addEligibleVideos"_s);
        addB->setAutoDefault(true);
        addB->setDefault(true);
        addB->setIconSize(QSize(14, 14));
        ap::setButton(*addB, ap::Button::Primary);
        addB->setIcon(iconForRole(ap::Glyph::Plus, ap::Button::Primary));
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, addB, [addB] {
            addB->setIcon(iconForRole(ap::Glyph::Plus, ap::Button::Primary));
        });

        auto *cancelB = new QPushButton(u"取消"_s, dlg);
        cancelB->setObjectName(u"cancelVideoExports"_s);
        cancelB->setAutoDefault(false);
        ap::setButton(*cancelB, ap::Button::Secondary);
        // Windows dialog button order: [Primary] [Cancel]
        shell.body->addLayout(phoneshrink::makeDialogButtonRow(addB, cancelB));

        auto refresh = [&] {
            banner->setText(QStringLiteral("可加入 %1 项 · 不可加入 %2 项").arg(choices.eligible).arg(choices.issues.size()));
            banner->setStatus(choices.issues.isEmpty() ? ap::Status::Active
                              : choices.eligible > 0   ? ap::Status::Warning
                                                       : ap::Status::Danger);
            eligBadge->setStatus(choices.eligible > 0 ? ap::Status::Success : ap::Status::Danger,
                                 choices.eligible > 0 ? QStringLiteral("可加入 %1 项").arg(choices.eligible) : u"无可用项"_s);
            if (dirLbl) dirLbl->setFullText(QDir::toNativeSeparators(exportDir));
            QStringList sections;
            for (const auto &[name, lines] : choices.videoChanges) sections << name + u'\n' + lines.join(u'\n');
            for (const auto &iss : choices.issues) sections << iss.source + u" · "_s + iss.reason;
            text->setPlainText(sections.join(u"\n\n"_s));
            addB->setEnabled(choices.eligible > 0);
        };
        refresh();
        if (chooseDir) connect(chooseDir, &QPushButton::clicked, dlg, [&] {
            const auto picked = pickFolder(exportDir, dlg);
            if (!self || !dlg || picked.isEmpty()) return;
            exportDir = picked;
            if (const auto next = queue.enqueueVideos(items, settings, exportDir, mode, effKeep, {}, issues, reviews, true);
                next.code == ActionCode::NeedsConflictChoice && next.exportChoices) choices = *next.exportChoices;
            else choices = {0, {{exportDir, next.message, true}}, {}, {}};
            refresh();
        });
        connect(cancelB, &QPushButton::clicked, dlg, &QDialog::reject);
        connect(addB, &QPushButton::clicked, dlg, &QDialog::accept);
        const int accepted = dlg->exec();
        if (!self || !dlg) return;
        if (accepted != QDialog::Accepted) return;
        if (fresh && !fresh()) {
            phoneshrink::showMessage(this, QMessageBox::Information, u"未加入队列"_s, u"视频库或设备已变化，请重新选择。"_s);
            return;
        }
        if (!self) return;
        res = queue.enqueueVideos(items, settings, exportDir, mode, effKeep, choices, issues, reviews);
    }
    if (!self) return;
    applyResult(res);
    if (res.ok()) present(); else if (!res.focusId.isEmpty()) showResult(res.focusId);
}

void Window::submitImages(const QList<SourceItem> &items, image::Preset jpegPreset, OutputMode mode,
                          bool keep, const std::function<bool()> &fresh, const FrozenPhotos *checked, const QList<ExportIssue> &issues) {
    const QPointer<Window> self(this);
    if (fresh && !fresh()) {
        phoneshrink::showMessage(this, QMessageBox::Information, u"未加入队列"_s, u"图片库或设备已变化，请重新选择。"_s);
        return;
    }
    const bool effKeep = phoneWritesAvailable && keep;
    QString exportDir = defaultFolder;
    auto res = queue.enqueueImages(items, jpegPreset, exportDir, mode, effKeep, {}, checked, issues);
    while (res.code == ActionCode::NeedsConflictChoice && res.exportChoices) {
        ExportChoices choices = *res.exportChoices;
        QPointer<QDialog> dlg(new QDialog(this));
        const auto dlgGuard = qScopeGuard([dlg] { if (dlg) delete dlg; });
        dlg->setObjectName(u"imageExportChoices"_s);
        dlg->resize(600, 420);
        dlg->setMinimumSize(480, 340);
        auto shell = buildDialogShell(dlg, u"确认待加入图片"_s);

        auto *banner = new ap::CalloutBanner({}, ap::Status::Warning, dlg);
        banner->label()->setObjectName(u"imageExportChoiceSummary"_s);
        ap::setTabularNumbers(*banner->label());
        auto *eligBadge = new ap::StatusBadge({}, ap::Status::Success, banner);
        banner->setTrailingWidget(eligBadge);
        shell.body->addWidget(banner);

        ap::ElidedLabel *dirLbl = nullptr;
        QPushButton *chooseDir = nullptr;
        if (mode == OutputMode::Computer) {
            auto *dirCard = new ap::SettingsCard(u"导出位置"_s, dlg);
            dirCard->setRowPadding(14, 8);
            dirLbl = new ap::ElidedLabel(QDir::toNativeSeparators(exportDir), Qt::ElideMiddle, dirCard);
            ap::setType(*dirLbl, ap::Type::Detail);
            chooseDir = new QPushButton(u"更换导出目录…"_s, dirCard);
            chooseDir->setObjectName(u"chooseImageExportDirectory"_s);
            chooseDir->setAutoDefault(false);
            chooseDir->setIcon(ap::icon(ap::Glyph::FolderOpen));
            chooseDir->setIconSize(QSize(14, 14));
            ap::setButton(*chooseDir, ap::Button::Secondary);
            dirCard->addRow(dirLbl, chooseDir);
            shell.body->addWidget(dirCard);
        }

        auto *detailHdr = new QLabel(u"未加入原因明细"_s, dlg);
        detailHdr->setTextFormat(Qt::PlainText);
        ap::setType(*detailHdr, ap::Type::Detail);
        QFont dhf = detailHdr->font();
        dhf.setWeight(QFont::DemiBold);
        detailHdr->setFont(dhf);
        shell.body->addWidget(detailHdr);

        auto *text = new QPlainTextEdit(dlg);
        text->setObjectName(u"imageExportIssues"_s);
        text->setReadOnly(true);
        text->setFont(ap::monoFont(12));
        applyTextEditTheme(text, false);
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, text, [text] { applyTextEditTheme(text, false); });
        shell.body->addWidget(text, 1);

        shell.body->addWidget(phoneshrink::makeHairline(dlg));
        auto *addB = new QPushButton(u"加入可处理项"_s, dlg);
        addB->setObjectName(u"addEligibleImages"_s);
        addB->setAutoDefault(true);
        addB->setDefault(true);
        addB->setIconSize(QSize(14, 14));
        ap::setButton(*addB, ap::Button::Primary);
        addB->setIcon(iconForRole(ap::Glyph::Plus, ap::Button::Primary));
        connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, addB, [addB] {
            addB->setIcon(iconForRole(ap::Glyph::Plus, ap::Button::Primary));
        });

        auto *cancelB = new QPushButton(u"取消"_s, dlg);
        cancelB->setObjectName(u"cancelImageExports"_s);
        cancelB->setAutoDefault(false);
        ap::setButton(*cancelB, ap::Button::Secondary);
        // Windows dialog button order: [Primary] [Cancel]
        shell.body->addLayout(phoneshrink::makeDialogButtonRow(addB, cancelB));

        auto refresh = [&] {
            banner->setText(QStringLiteral("可加入 %1 张 · 不可加入 %2 张").arg(choices.eligible).arg(choices.issues.size()));
            banner->setStatus(choices.issues.isEmpty() ? ap::Status::Active
                              : choices.eligible > 0   ? ap::Status::Warning
                                                       : ap::Status::Danger);
            eligBadge->setStatus(choices.eligible > 0 ? ap::Status::Success : ap::Status::Danger,
                                 choices.eligible > 0 ? QStringLiteral("可加入 %1 张").arg(choices.eligible) : u"无可用项"_s);
            if (dirLbl) dirLbl->setFullText(QDir::toNativeSeparators(exportDir));
            QStringList lines;
            for (const auto &iss : choices.issues) lines << iss.source + u" · "_s + iss.reason;
            text->setPlainText(lines.join(u'\n'));
            addB->setEnabled(choices.eligible > 0);
        };
        refresh();
        if (chooseDir) connect(chooseDir, &QPushButton::clicked, dlg, [&] {
            const auto picked = pickFolder(exportDir, dlg);
            if (!self || !dlg || picked.isEmpty()) return;
            exportDir = picked;
            if (const auto next = queue.enqueueImages(items, jpegPreset, exportDir, mode, effKeep, {}, checked, issues, true);
                next.code == ActionCode::NeedsConflictChoice && next.exportChoices) choices = *next.exportChoices;
            else choices = {0, {{exportDir, next.message, true}}};
            refresh();
        });
        connect(cancelB, &QPushButton::clicked, dlg, &QDialog::reject);
        connect(addB, &QPushButton::clicked, dlg, &QDialog::accept);
        const int accepted = dlg->exec();
        if (!self || !dlg) return;
        if (accepted != QDialog::Accepted) return;
        if (fresh && !fresh()) {
            phoneshrink::showMessage(this, QMessageBox::Information, u"未加入队列"_s, u"图片库或设备已变化，请重新选择。"_s);
            return;
        }
        if (!self) return;
        res = queue.enqueueImages(items, jpegPreset, exportDir, mode, effKeep, choices, checked, issues);
    }
    if (!self) return;
    applyResult(res);
    if (res.ok()) present(); else if (!res.focusId.isEmpty()) showResult(res.focusId);
}

const Job *Window::selected() const {
    const auto rows = table->selectionModel()->selectedRows();
    if (rows.isEmpty()) return nullptr;
    const auto id = model->idAt(rows.first().row());
    for (const auto &j : queue.jobs()) if (j.id == id) return &j;
    return nullptr;
}

void Window::changed() {
    const auto prevId = selected() ? selected()->id : shownJobId;
    const auto visibleDrafts = queue.draftCount(true);
    qsizetype active = 0;
    for (const auto &j : queue.jobs()) if (!j.draft && !j.final()) ++active;
    if (views->currentIndex() == Execution && active == 0 && !prevId.isEmpty())
        for (const auto &j : queue.jobs()) if (j.id == prevId && !j.draft && j.final()) { views->setCurrentIndex(History); break; }
    model->reload();
    int targetRow = prevId.isEmpty() ? -1 : model->rowOf(prevId);
    if (targetRow < 0 && model->rowCount() > 0) targetRow = 0;
    if (targetRow >= 0) table->selectRow(targetRow);

    views->setTabText(Drafts, QStringLiteral("待开始 (%1)").arg(visibleDrafts));
    views->setTabText(Execution, QStringLiteral("执行中 (%1)").arg(active));
    views->setTabText(History, phoneWritesAvailable ? u"历史与备份"_s : u"保存历史"_s);

    const bool hasErr = !queue.error().isEmpty();
    summary->setText(hasErr ? queue.error() : QStringLiteral("共 %1 项").arg(queue.jobs().size()));
    summary->setToolTip(hasErr ? queue.error() : QStringLiteral("队列中共有 %1 项任务").arg(queue.jobs().size()));
    if (ap::usesSystemPalette()) {
        summary->setStyleSheet({});
        ap::setStatus(*summary, hasErr ? ap::Status::Danger : ap::Status::Neutral);
    } else {
        const auto st = ap::statusColors(hasErr ? ap::Status::Danger : ap::Status::Neutral);
        summary->setAutoFillBackground(false);
        summary->setStyleSheet(QStringLiteral(
            "QLabel { background-color: %1; color: %2; border-radius: 9px; padding: 2px 9px; }")
            .arg(st.surface.name(), st.ink.name()));
    }

    refreshControls();
    tick();
    selectChanged();
}

void Window::refreshControls() {
    const auto visibleDrafts = queue.draftCount(true);
    const auto runnableDrafts = queue.draftCount(false);
    clearDraftsBtn->setVisible(views->currentIndex() == Drafts);
    clearDraftsBtn->setEnabled(visibleDrafts > 0);
    reviewBatch->setVisible(views->currentIndex() == Drafts && phoneWritesAvailable);

    if (queue.busy()) {
        startBtn->setText(u"暂停队列"_s);
        startBtn->setIcon(iconForRole(ap::Glyph::Pause, ap::Button::Primary));
        startBtn->setEnabled(true);
    } else if (views->currentIndex() == Drafts && visibleDrafts > 0) {
        startBtn->setText(u"开始任务"_s);
        startBtn->setIcon(iconForRole(ap::Glyph::Play, ap::Button::Primary));
        startBtn->setEnabled(connectionSelected && runnableDrafts > 0 && queue.storeOpen());
    } else {
        startBtn->setText(u"继续任务"_s);
        startBtn->setIcon(iconForRole(ap::Glyph::Play, ap::Button::Primary));
        startBtn->setEnabled(connectionSelected && queue.hasBatchWork() && queue.storeOpen());
    }
}

void Window::tick() {
    const auto p = queue.progress();
    const bool busy = queue.busy();
    if (auto *bar = static_cast<SurfaceBar *>(transferStrip)) bar->setActiveTint(busy);

    if (p.phase.isEmpty()) {
        if (busy) {
            transferDot->setStatus(ap::Status::Active);
            transferDot->setPulsing(true);
            setElidedOrLabelText(transfer, u"正在处理…"_s);
        } else if (queue.hasBatchWork()) {
            transferDot->setStatus(ap::Status::Warning);
            transferDot->setPulsing(false);
            setElidedOrLabelText(transfer, u"队列已暂停"_s);
        } else {
            transferDot->setStatus(ap::Status::Neutral);
            transferDot->setPulsing(false);
            setElidedOrLabelText(transfer, u"队列空闲"_s);
        }
        progress->setVisible(false);
        return;
    }

    transferDot->setStatus(ap::Status::Active);
    transferDot->setPulsing(true);
    setElidedOrLabelText(transfer, progressCaption(p));
    progress->setVisible(true);
    if (std::isfinite(p.done) && std::isfinite(p.total) && p.total > 0.0) {
        ap::updateProgress(*progress, p.done, p.total);
    } else {
        ap::setBusyProgress(*progress);
    }
}

void Window::selectChanged() { renderSelection(selected()); }

void Window::renderSelection(const Job *j) {
    if (!j) {
        selectedSourcePath.clear();
        setElidedOrLabelText(selectedTitle, u"未选择任务"_s);
        if (detailSubtitle) detailSubtitle->hide();
        if (copyPathBtn) copyPathBtn->setVisible(false);
        if (selectedBadge) selectedBadge->hide();
        selectedState->clear();
        details->clear();
        ap::setButton(*approveBtn, ap::Button::Secondary);
        approveBtn->setIcon(iconForRole(ap::Glyph::Check, ap::Button::Secondary));
        for (auto *b : {approveBtn, saveInsteadBtn, previewBtn, reportBtn, retryBtn, backupBtn, cancelBtn}) b->setEnabled(false);
        return;
    }

    shownJobId = j->id;
    selectedSourcePath = QString::fromUtf8(j->inputName());
    setElidedOrLabelText(selectedTitle, jobName(*j));
    selectedState->setText(stateText(*j));

    if (selectedBadge) {
        const auto st = statusForState(j->state);
        selectedBadge->setStatus(st, stateText(*j));
        selectedBadge->setPulsing(j->state == State::Running);
        selectedBadge->show();
    }
    if (copyPathBtn) copyPathBtn->setVisible(!selectedSourcePath.isEmpty());

    if (detailSubtitle) {
        if (j->asset.valid() && j->inputBytes() > 0) {
            const double pct = (1.0 - double(j->asset.bytes) / double(j->inputBytes())) * 100.0;
            setElidedOrLabelText(detailSubtitle, QStringLiteral("%1 → %2（节省 %3%）")
                                     .arg(sizeText(qint64(j->inputBytes())), sizeText(j->asset.bytes))
                                     .arg(pct, 0, 'f', 1));
            detailSubtitle->show();
        } else {
            setElidedOrLabelText(detailSubtitle, QStringLiteral("%1 · %2").arg(reviewDeviceLabel(*j), sizeText(qint64(j->inputBytes()))));
            detailSubtitle->show();
        }
    }

    QStringList lines{QStringLiteral("来源：%1 · %2").arg(reviewDeviceLabel(*j), sizeText(qint64(j->inputBytes()))),
                      QStringLiteral("原路径：%1").arg(selectedSourcePath),
                      QStringLiteral("输出：%1").arg(targetLabel(*j))};
    if (!j->target.isEmpty() && j->mode == OutputMode::Computer) lines << QStringLiteral("导出路径：%1").arg(QDir::toNativeSeparators(j->target));
    if (j->asset.valid()) {
        const double pct = j->inputBytes() ? (1.0 - double(j->asset.bytes) / double(j->inputBytes())) * 100.0 : 0.0;
        lines << QStringLiteral("成品：%1（节省 %2%）").arg(sizeText(j->asset.bytes)).arg(pct, 0, 'f', 1);
    }
    if (j->hasLocalBackup()) lines << QStringLiteral("本地原件备份：%1").arg(sizeText(j->backup.bytes));
    if (!j->detail.isEmpty()) lines << QStringLiteral("状态说明：%1").arg(j->detail);
    details->setPlainText(lines.join(u'\n'));

    const bool canApprove = j->state == State::NeedsReview && j->isPhone() && j->asset.valid() && queue.reviewDeviceIssue(*j).isEmpty();
    approveBtn->setEnabled(canApprove);
    const auto approveRole = canApprove ? ap::Button::Primary : ap::Button::Secondary;
    ap::setButton(*approveBtn, approveRole);
    approveBtn->setIcon(iconForRole(ap::Glyph::Check, approveRole));

    saveInsteadBtn->setEnabled(j->canSaveInstead());
    previewBtn->setEnabled(j->asset.valid() && !j->inFlight() && !j->restore() && !j->final());
    reportBtn->setEnabled(!j->report.isEmpty() || !j->detail.isEmpty());
    if (j->draft) {
        retryBtn->setText(u"修改预设"_s);
        retryBtn->setIcon(ap::icon(ap::Glyph::Sliders));
        retryBtn->setEnabled(true);
    } else if (queue.canRequestMtpRollback(*j)) {
        retryBtn->setText(u"继续 / 恢复"_s);
        retryBtn->setIcon(ap::icon(ap::Glyph::RotateCcw));
        retryBtn->setEnabled(true);
    } else {
        retryBtn->setText(u"重试"_s);
        retryBtn->setIcon(ap::icon(ap::Glyph::RotateCcw));
        const bool canRetry = j->state == State::Failed || j->state == State::Paused ||
                              (j->state == State::Cancelled && j->writePhase == 0);
        retryBtn->setEnabled(canRetry);
    }
    backupBtn->setEnabled(j->hasLocalBackup() && !j->inFlight() && (!j->isPhone() || j->final() || j->writePhase == 2));
    if (!j->final() && queue.canCancel(*j)) {
        cancelBtn->setText(j->draft ? u"移除"_s : u"取消"_s);
        cancelBtn->setIcon(iconForRole(j->draft ? ap::Glyph::Trash2 : ap::Glyph::X, ap::Button::Danger));
        cancelBtn->setEnabled(true);
    } else if (queue.canDiscardCache(*j)) {
        cancelBtn->setText(u"清理缓存"_s);
        cancelBtn->setIcon(iconForRole(ap::Glyph::Trash2, ap::Button::Danger));
        cancelBtn->setEnabled(true);
    } else if (j->final()) {
        cancelBtn->setText(u"删除记录"_s);
        cancelBtn->setIcon(iconForRole(ap::Glyph::Trash2, ap::Button::Danger));
        cancelBtn->setEnabled(true);
    } else {
        cancelBtn->setText(u"取消"_s);
        cancelBtn->setIcon(iconForRole(ap::Glyph::X, ap::Button::Danger));
        cancelBtn->setEnabled(false);
    }
}

void Window::showReport() {
    const auto *j = selected(); if (!j) return;
    const QString name = jobName(*j);
    const QString stateStr = stateText(*j);
    const ap::Status statusRole = statusForState(j->state);
    const qint64 inBytes = qint64(j->inputBytes());
    const bool hasAsset = j->asset.valid();
    const qint64 outBytes = hasAsset ? j->asset.bytes : -1;
    const double savedPct = (hasAsset && inBytes > 0) ? (1.0 - double(outBytes) / double(inBytes)) * 100.0 : 0.0;
    const auto enc = !j->report[u"encoder"_s].toString().isEmpty() ? j->report[u"encoder"_s].toString() : j->plan[u"encoder"_s].toString();
    const int w = j->report[u"width"_s].toInt() > 0 ? j->report[u"width"_s].toInt() : j->plan[u"width"_s].toInt();
    const int h = j->report[u"height"_s].toInt() > 0 ? j->report[u"height"_s].toInt() : j->plan[u"height"_s].toInt();
    const QString modeStr = modeText(j->mode);
    const bool isImage = j->isImage();

    QStringList lines{QStringLiteral("文件：%1").arg(name),
                      QStringLiteral("模式：%1").arg(modeStr),
                      QStringLiteral("状态：%1").arg(stateStr),
                      QStringLiteral("原文件大小：%1").arg(sizeText(inBytes))};
    if (hasAsset) {
        lines << QStringLiteral("压缩成品大小：%1（节省 %2%）").arg(sizeText(outBytes)).arg(savedPct, 0, 'f', 1);
    }
    if (!enc.isEmpty()) lines << QStringLiteral("编码器：%1").arg(enc);
    if (w > 0 && h > 0) lines << QStringLiteral("分辨率：%1 × %2").arg(w).arg(h);
    if (!j->target.isEmpty() && j->mode == OutputMode::Computer) {
        lines << QStringLiteral("导出路径：%1").arg(QDir::toNativeSeparators(j->target));
    }
    if (const auto checks = j->report[u"checks"_s].toArray(); !checks.isEmpty()) {
        lines << u"\n校验项："_s;
        for (const auto &v : checks) {
            const auto c = v.toObject();
            QString tag;
            if (c.contains(u"verdict"_s)) {
                switch (c[u"verdict"_s].toInt(-1)) {
                case int(media::Verdict::Pass): tag = u"通过"_s; break;
                case int(media::Verdict::Review): tag = u"需复核"_s; break;
                case int(media::Verdict::Note): tag = u"提示"_s; break;
                default: tag = u"未通过"_s; break;
                }
            } else {
                tag = c[u"passed"_s].toBool() ? u"通过"_s : u"未通过"_s;
            }
            const auto cname = c[u"name"_s].toString();
            const auto detail = c[u"detail"_s].toString();
            lines << (cname.isEmpty() ? QStringLiteral("  [%1] %2").arg(tag, detail)
                                      : QStringLiteral("  [%1] %2：%3").arg(tag, cname, detail));
        }
    }
    if (!j->detail.isEmpty()) lines << QStringLiteral("\n说明：%1").arg(j->detail);
    const QString fullReport = lines.join(u'\n');

    if (auto *prev = findChild<QDialog *>(u"queueReportWindow"_s)) prev->close();
    auto *dlg = new QDialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setObjectName(u"queueReportWindow"_s);
    dlg->resize(640, 480);
    dlg->setMinimumSize(520, 360);
    auto shell = buildDialogShell(dlg, u"任务报告"_s);

    // Top Summary Metric Card
    auto *summaryCard = new ap::SettingsCard({}, dlg);
    summaryCard->setRowPadding(14, 10);

    auto *titleBox = new QWidget(summaryCard);
    auto *titleRow = new QHBoxLayout(titleBox);
    titleRow->setContentsMargins(0, 0, 0, 0);
    titleRow->setSpacing(8);
    titleRow->addWidget(new GlyphWidget(isImage ? ap::Glyph::FileImage : ap::Glyph::FileVideo, 16, titleBox), 0, Qt::AlignVCenter);
    auto *nameLbl = new ap::ElidedLabel(name, Qt::ElideMiddle, titleBox);
    ap::setType(*nameLbl, ap::Type::Section);
    titleRow->addWidget(nameLbl, 1);

    auto *badge = new ap::StatusBadge(stateStr, statusRole, summaryCard);
    summaryCard->addRow(titleBox, badge);

    auto *metricsHost = new QWidget(summaryCard);
    auto *metricsRow = new QHBoxLayout(metricsHost);
    metricsRow->setContentsMargins(0, 0, 0, 0);
    metricsRow->setSpacing(14);
    auto addMetric = [&](const QString &k, const QString &v, bool stretchElide = false) {
        auto *col = new QVBoxLayout;
        col->setContentsMargins(0, 0, 0, 0);
        col->setSpacing(2);
        auto *kl = new QLabel(k, metricsHost);
        kl->setTextFormat(Qt::PlainText);
        ap::setType(*kl, ap::Type::Caption);
        QLabel *vl = nullptr;
        if (stretchElide) {
            auto *el = new ap::ElidedLabel(v, Qt::ElideRight, metricsHost);
            el->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
            vl = el;
        } else {
            vl = new QLabel(v, metricsHost);
            vl->setTextFormat(Qt::PlainText);
            vl->setContentsMargins(0, 0, 4, 0);
        }
        QFont vf = ap::font(ap::Type::Detail, vl->font());
        vf.setWeight(QFont::DemiBold);
        vl->setFont(vf);
        ap::setTabularNumbers(*vl);
        if (!stretchElide) {
            vl->setMinimumWidth(vl->fontMetrics().horizontalAdvance(v) + 10);
        }
        col->addWidget(kl);
        col->addWidget(vl);
        metricsRow->addLayout(col, stretchElide ? 1 : 0);
    };
    if (hasAsset) {
        addMetric(u"体积变化"_s, QStringLiteral("%1 → %2 (-%3%)").arg(sizeText(inBytes), sizeText(outBytes)).arg(savedPct, 0, 'f', 1));
    } else {
        addMetric(u"原文件大小"_s, sizeText(inBytes));
    }
    addMetric(u"输出方式"_s, modeStr);
    const bool hasSpec = !enc.isEmpty() || (w > 0 && h > 0);
    if (hasSpec) {
        QString spec;
        if (!enc.isEmpty()) spec = enc;
        if (w > 0 && h > 0) spec += (spec.isEmpty() ? QString{} : u" · "_s) + QStringLiteral("%1×%2").arg(w).arg(h);
        addMetric(u"规格"_s, spec, true);
    } else {
        metricsRow->addStretch(1);
    }
    summaryCard->addFullRow(metricsHost);
    shell.body->addWidget(summaryCard);

    // Monospace Read-Only Report Log Card
    auto *view = new QPlainTextEdit(dlg);
    view->setObjectName(u"queueReportText"_s);
    view->setReadOnly(true);
    view->setFont(ap::monoFont(12));
    view->setPlainText(fullReport);
    applyTextEditTheme(view, false);
    connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, view, [view] { applyTextEditTheme(view, false); });
    shell.body->addWidget(view, 1);

    shell.body->addWidget(phoneshrink::makeHairline(dlg));
    auto *copyBtn = new QPushButton(u"复制报告"_s, dlg);
    copyBtn->setObjectName(u"queueReportCopy"_s);
    copyBtn->setAutoDefault(false);
    copyBtn->setIcon(ap::icon(ap::Glyph::Copy));
    copyBtn->setIconSize(QSize(14, 14));
    ap::setButton(*copyBtn, ap::Button::Secondary);
    connect(copyBtn, &QPushButton::clicked, dlg, [copyBtn, fullReport] {
        if (auto *cb = QGuiApplication::clipboard()) cb->setText(fullReport);
        ap::ToastChip::showNear(copyBtn, u"已复制报告"_s, ap::Status::Success, 1400);
    });

    auto *closeBtn = new QPushButton(u"关闭"_s, dlg);
    closeBtn->setObjectName(u"queueReportClose"_s);
    closeBtn->setAutoDefault(true);
    closeBtn->setDefault(true);
    ap::setButton(*closeBtn, ap::Button::Primary);
    connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::reject);

    shell.body->addLayout(phoneshrink::makeDialogButtonRow(nullptr, closeBtn, copyBtn));
    dlg->show();
}

void Window::previewSelected() {
    const auto *j = selected(); if (!j || !j->asset.valid() || j->restore()) return;
    if (!j->isImage()) {
        if (!reviewTools || reviewTools->ffplay.isEmpty() || !QFileInfo(reviewTools->ffplay).isFile()) {
            notice(u"未找到内置视频预览播放器（ffplay.exe）"_s, ap::Status::Warning);
            return;
        }
        const auto outPath = assetPath(queue.workspace(), *j);
        if (outPath.isEmpty() || !QFileInfo(runtime::fileApiPath(outPath)).isFile()) {
            notice(u"本地预览成品文件不存在或已被清理"_s, ap::Status::Warning);
            return;
        }
        stopReviewPlayer();
        reviewPlayerJobId = j->id;
        const int w = j->report[u"width"_s].toInt() > 0 ? j->report[u"width"_s].toInt() : j->plan[u"width"_s].toInt();
        const int h = j->report[u"height"_s].toInt() > 0 ? j->report[u"height"_s].toInt() : j->plan[u"height"_s].toInt();
        const auto *scr = screen() ? screen() : QGuiApplication::primaryScreen();
        const QSize avail = scr ? scr->availableGeometry().size() : QSize(1280, 720);
        QJsonObject vStream;
        if (w > 0 && h > 0) { vStream[u"width"_s] = w; vStream[u"height"_s] = h; }
        const QSize win = media::playWindowSize(vStream, avail);
        reviewPlayer->setWorkingDirectory(reviewTools->workspace);
        auto env = reviewTools->environment();
        if (QGuiApplication::platformName() == u"offscreen"_s) {
            const auto sdlVideo = qEnvironmentVariable("SDL_VIDEODRIVER");
            const auto sdlAudio = qEnvironmentVariable("SDL_AUDIODRIVER");
            if (!sdlVideo.isEmpty()) env.insert(u"SDL_VIDEODRIVER"_s, sdlVideo);
            if (!sdlAudio.isEmpty()) env.insert(u"SDL_AUDIODRIVER"_s, sdlAudio);
        }
        reviewPlayer->setProcessEnvironment(env);
        reviewPlayer->start(reviewTools->ffplay, {
            u"-hide_banner"_s, u"-loglevel"_s, u"error"_s, u"-nostats"_s, u"-autoexit"_s,
            u"-protocol_whitelist"_s, u"file"_s,
            u"-x"_s, QString::number(win.width()), u"-y"_s, QString::number(win.height()),
            u"-window_title"_s, jobName(*j), u"-i"_s, outPath
        });
        return;
    }
    cancelImagePreview();
    const auto token = ++imagePreviewToken;
    const auto cancel = imagePreviewCancel = std::make_shared<image::Cancel>(false);
    const auto jobCopy = *j;
    const auto title = jobName(*j);
    QString caption = QStringLiteral("%1 → %2").arg(sizeText(qint64(j->inputBytes())), sizeText(j->asset.bytes));
    if (j->inputBytes() > 0 && j->asset.bytes >= 0 && j->asset.bytes < qint64(j->inputBytes())) {
        const double pct = (1.0 - double(j->asset.bytes) / double(j->inputBytes())) * 100.0;
        caption += QStringLiteral(" · 节省 %1%").arg(pct, 0, 'f', 1);
    }
    auto *watcher = new QFutureWatcher<image::PreviewFrames>(this);
    const QPointer<Window> self(this);
    connect(watcher, &QFutureWatcher<image::PreviewFrames>::finished, this, [self, watcher, token, title, caption] {
        const auto frames = watcher->result(); watcher->deleteLater();
        if (!self || token != self->imagePreviewToken) return;
        if (frames.fit.isNull()) { self->notice(u"无法加载图片预览"_s, ap::Status::Warning); return; }
        self->showImageReviewDialog(title, caption, frames);
    });
    const qreal dpr = qMax<qreal>(1.0, devicePixelRatioF());
    watcher->setFuture(QtConcurrent::run(&previewPool, [this, jobCopy, cancel, dpr] {
        return queue.reviewImagePreview(jobCopy, QSize(960, 640) * dpr, QSize(600, 600) * dpr, *cancel);
    }));
}

void Window::showImageReviewDialog(const QString &title, const QString &caption, const image::PreviewFrames &frames) {
    if (imageReviewDialog) imageReviewDialog->close();
    auto *dlg = new QDialog(this);
    dlg->setObjectName(u"queueImageReviewDialog"_s);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->resize(860, 640);
    dlg->setMinimumSize(640, 480);

    ap::WindowChrome::Options chromeOpts;
    chromeOpts.kind = ap::WindowChrome::Kind::SecondaryWindow;
    chromeOpts.height = ap::metric::titleBarDialog;
    chromeOpts.showIcon = true;
    chromeOpts.showTitle = true;
    chromeOpts.minimizable = false;
    chromeOpts.maximizable = true;
    dlg->setWindowTitle(u"图片预览 · "_s + title);
    auto *dlgChrome = ap::WindowChrome::attach(dlg, chromeOpts);

    auto *root = new QVBoxLayout(dlg);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    if (dlgChrome) dlgChrome->insertIntoLayout(root);

    // Quick Look Metadata & View Mode Bar
    auto *metaBar = new SurfaceBar(SurfaceBar::Kind::StageHeader, dlg);
    metaBar->setFixedHeight(42);
    auto *metaRow = new QHBoxLayout(metaBar);
    metaRow->setContentsMargins(ap::space::section, 0, ap::space::section, 0);
    metaRow->setSpacing(8);

    auto *sizeBadge = new ap::StatusBadge(caption, ap::Status::Active, metaBar);
    metaRow->addWidget(sizeBadge, 0, Qt::AlignVCenter);
    if (frames.colorLimited) {
        auto *colorBadge = new ap::StatusBadge(u"广色域已转 sRGB 预览"_s, ap::Status::Warning, metaBar);
        metaRow->addWidget(colorBadge, 0, Qt::AlignVCenter);
    }
    metaRow->addStretch(1);

    // Dark Cinema Stage (preserves exact queueImageReviewCanvas QLabel & HiDPI fit pixmap contract)
    auto *scroll = new CinemaStageScroll(dlg);
    auto *img = new QLabel(scroll);
    img->setObjectName(u"queueImageReviewCanvas"_s);
    img->setAlignment(Qt::AlignCenter);
    img->setContentsMargins(16, 16, 16, 16);

    const qreal dpr = qMax<qreal>(1.0, dlg->devicePixelRatioF());
    QPixmap fitPm = QPixmap::fromImage(frames.fit);
    fitPm.setDevicePixelRatio(dpr);
    QPixmap detailPm = frames.detail.isNull() ? QPixmap{} : QPixmap::fromImage(frames.detail);
    if (!detailPm.isNull()) detailPm.setDevicePixelRatio(dpr);
    img->setPixmap(fitPm);
    scroll->setWidget(img);

    if (!detailPm.isNull()) {
        auto *modeGroup = new ap::SegmentedGroup(metaBar);
        auto *btnGroup = new QButtonGroup(modeGroup);
        btnGroup->setExclusive(true);

        auto *fitBtn = new QPushButton(u"适应窗口"_s, modeGroup);
        fitBtn->setObjectName(u"queueImageReviewFit"_s);
        fitBtn->setCheckable(true);
        fitBtn->setChecked(true);
        fitBtn->setIcon(ap::icon(ap::Glyph::Eye));
        fitBtn->setIconSize(QSize(13, 13));

        auto *detailBtn = new QPushButton(u"1:1 细节"_s, modeGroup);
        detailBtn->setObjectName(u"queueImageReviewDetail"_s);
        detailBtn->setCheckable(true);
        detailBtn->setIcon(ap::icon(ap::Glyph::ZoomIn));
        detailBtn->setIconSize(QSize(13, 13));

        btnGroup->addButton(fitBtn, 0);
        btnGroup->addButton(detailBtn, 1);
        modeGroup->addButton(fitBtn);
        modeGroup->addButton(detailBtn);
        metaRow->addWidget(modeGroup, 0, Qt::AlignVCenter);

        connect(fitBtn, &QPushButton::toggled, dlg, [img, fitPm](bool on) {
            if (on) img->setPixmap(fitPm);
        });
        connect(detailBtn, &QPushButton::toggled, dlg, [img, detailPm](bool on) {
            if (on) img->setPixmap(detailPm);
        });
    }

    root->addWidget(metaBar);
    root->addWidget(scroll, 1);

    // Footer Bar (Windows order: subtle hint on left, [关闭] on right)
    auto *footer = new SurfaceBar(SurfaceBar::Kind::StatusBar, dlg);
    auto *footRow = new QHBoxLayout(footer);
    footRow->setContentsMargins(ap::space::section, 10, ap::space::section, 10);
    footRow->setSpacing(10);

    const QString dimText = QStringLiteral("预览画幅 %1 × %2 · 核对画质后可在队列中「批准写回」或「改存电脑」")
                                .arg(frames.fit.width()).arg(frames.fit.height());
    auto *hintLbl = new ap::ElidedLabel(dimText, Qt::ElideRight, footer);
    ap::setType(*hintLbl, ap::Type::Detail);
    ap::setTabularNumbers(*hintLbl);

    auto *closeBtn = new QPushButton(u"关闭"_s, footer);
    closeBtn->setObjectName(u"queueImageReviewClose"_s);
    closeBtn->setAutoDefault(true);
    closeBtn->setDefault(true);
    ap::setButton(*closeBtn, ap::Button::Primary);
    connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::reject);

    footRow->addWidget(hintLbl, 1, Qt::AlignVCenter);
    footRow->addWidget(closeBtn, 0, Qt::AlignVCenter);
    root->addWidget(footer);

    imageReviewDialog = dlg;
    dlg->show();
}

void Window::editDraftPreset() {
    const auto *j = selected(); if (!j || !j->draft) return;
    const auto id = j->id;
    const bool isImage = j->isImage();
    const QString name = jobName(*j);
    const auto currentSettings = j->settings;
    const auto currentPlan = j->plan;
    const auto currentImgOut = isImage ? imageOutputFormat(*j) : image::Format::Unknown;
    const QPointer<Window> self(this);
    QPointer<QDialog> dlg(new QDialog(this));
    const auto dlgGuard = qScopeGuard([dlg] { if (dlg) delete dlg; });
    dlg->setMinimumWidth(420);
    auto shell = buildDialogShell(dlg, isImage ? u"修改图片预设"_s : u"修改视频预设"_s);

    auto *fileRow = new QHBoxLayout;
    fileRow->setContentsMargins(2, 0, 2, 0);
    fileRow->setSpacing(8);
    fileRow->addWidget(new GlyphWidget(isImage ? ap::Glyph::FileImage : ap::Glyph::FileVideo, 16, dlg), 0, Qt::AlignVCenter);
    auto *fileLbl = new ap::ElidedLabel(name, Qt::ElideMiddle, dlg);
    ap::setType(*fileLbl, ap::Type::Callout);
    fileRow->addWidget(fileLbl, 1);
    shell.body->addLayout(fileRow);

    auto *card = new ap::SettingsCard(isImage ? u"图片压缩参数"_s : u"视频压缩参数"_s, dlg);
    auto *box = new QComboBox(card);
    ap::setField(*box);
    box->setMinimumWidth(190);
    QComboBox *phoneBox = nullptr;
    if (!isImage) {
        box->setObjectName(u"quickQuality"_s);
        const auto quick = media::quickPreset(currentSettings);
        if (!quick) box->addItem(u"保持当前自定义设置"_s, 0);
        box->addItem(u"更小体积"_s, media::PresetCompact);
        box->addItem(u"均衡"_s, media::PresetBalanced);
        box->addItem(u"高质量"_s, media::PresetHigh);
        if (quick) {
            if (const int idx = box->findData(*quick); idx >= 0) box->setCurrentIndex(idx);
        } else {
            box->setCurrentIndex(0);
        }
        card->addRow(u"压缩质量"_s, box, u"修改仅作用于当前待开始任务，不会影响全局默认设置"_s);
        if (currentSettings.player == media::Player::Compatible) {
            phoneBox = new QComboBox(card);
            phoneBox->setObjectName(u"draftPhonePolicy"_s);
            ap::setField(*phoneBox);
            phoneBox->setMinimumWidth(190);
            phoneBox->addItem(u"按手机兼容上限"_s, int(media::Phone::Limit));
            phoneBox->addItem(u"保留所选规格"_s, int(media::Phone::Preserve));
            if (currentSettings.phone == media::Phone::Preserve) phoneBox->setCurrentIndex(1);
            else phoneBox->setCurrentIndex(0);
            card->addRow(u"超出手机规格时"_s, phoneBox);
        }
    } else {
        box->setObjectName(u"queuePresetChoice"_s);
        const auto plan = image::Plan::fromJson(currentPlan);
        const auto outFmt = plan ? plan->outputFormat() : currentImgOut;
        if (outFmt == image::Format::Png || outFmt == image::Format::Tiff) {
            box->addItem(outFmt == image::Format::Tiff ? u"无损（TIFF）"_s : u"无损（PNG）"_s, int(image::Preset::Lossless));
        } else if (outFmt == image::Format::WebP) {
            box->addItem(u"高质量"_s, int(image::Preset::High));
            box->addItem(u"均衡"_s, int(image::Preset::Balanced));
            box->addItem(u"更小体积"_s, int(image::Preset::Compact));
            box->addItem(u"无损（WebP）"_s, int(image::Preset::Lossless));
        } else {
            box->addItem(u"高质量"_s, int(image::Preset::High));
            box->addItem(u"均衡"_s, int(image::Preset::Balanced));
            box->addItem(u"更小体积"_s, int(image::Preset::Compact));
        }
        if (plan) {
            image::Preset curPreset = plan->preset;
            if (plan->ruleVersion != 1 && curPreset != image::Preset::Lossless) {
                curPreset = plan->jpegQuality >= 90 ? image::Preset::High
                          : plan->jpegQuality <= 78 ? image::Preset::Compact : image::Preset::Balanced;
            }
            if (const int idx = box->findData(int(curPreset)); idx >= 0) box->setCurrentIndex(idx);
        }
        card->addRow(u"压缩预设"_s, box, u"保存后将更新此待开始任务的编码档位"_s);
    }
    shell.body->addWidget(card);
    shell.body->addWidget(phoneshrink::makeHairline(dlg));

    auto *saveBtn = new QPushButton(u"保存"_s, dlg);
    saveBtn->setObjectName(isImage ? u"queuePresetSave"_s : u"advancedAccept"_s);
    saveBtn->setAutoDefault(true);
    saveBtn->setDefault(true);
    ap::setButton(*saveBtn, ap::Button::Primary);

    auto *cancelB = new QPushButton(u"取消"_s, dlg);
    cancelB->setAutoDefault(false);
    ap::setButton(*cancelB, ap::Button::Secondary);

    // Windows dialog button order: [保存] [取消]
    shell.body->addLayout(phoneshrink::makeDialogButtonRow(saveBtn, cancelB));
    connect(saveBtn, &QPushButton::clicked, dlg, &QDialog::accept);
    connect(cancelB, &QPushButton::clicked, dlg, &QDialog::reject);

    const int accepted = dlg->exec();
    if (!self || !dlg || accepted != QDialog::Accepted) return;
    if (isImage) {
        applyResult(queue.setDraftPreset(id, image::Preset(box->currentData().toInt())));
        return;
    }
    const int chosenLevel = box->currentData().toInt();
    auto next = chosenLevel > 0 ? media::withQuickPreset(currentSettings, chosenLevel) : currentSettings;
    if (phoneBox) {
        if (chosenLevel > 0 || currentSettings.phone != media::Phone::Ask || media::phoneChoiceNeeded(next))
            next.phone = media::Phone(phoneBox->currentData().toInt());
    }
    if (next.phone == media::Phone::Ask && media::phoneChoiceNeeded(next)) next.phone = media::Phone::Limit;
    applyResult(queue.setDraftVideoSettings(id, next));
}

void Window::showSettings() {
    const QPointer<Window> self(this);
    const ap::ThemePreference initialTheme = ap::themePreference();
    const ap::BackdropPreference initialBackdrop = ap::backdropPreference();

    QPointer<QDialog> dlg(new QDialog(this));
    const auto dlgGuard = qScopeGuard([dlg] { if (dlg) delete dlg; });
    dlg->setObjectName(u"queueSettingsWindow"_s);
    dlg->resize(600, 600);
    dlg->setMinimumSize(520, 460);
    auto shell = buildDialogShell(dlg, u"软件设置"_s);

    const QString defWs = runtime::canonicalLocalPath(queue.workspace());
    const QString defRt = defaultRuntimeDirectory();
    const auto isDefaultWork = [&](const QString &p) {
        const QString c = runtime::canonicalLocalPath(p);
        return c.isEmpty() || c.compare(defWs, Qt::CaseInsensitive) == 0 ||
               (!defRt.isEmpty() && c.compare(defRt, Qt::CaseInsensitive) == 0);
    };
    QString pendingExport = defaultFolder;
    QString pendingWork = queue.usingCustomWorkDirectory() ? runtime::canonicalLocalPath(queue.newWorkDirectory()) : QString{};
    bool clearedOfflineWork = false;
    const auto workDisplay = [&] {
        if (!pendingWork.isEmpty()) return QDir::toNativeSeparators(pendingWork);
        const QString defShown = QDir::toNativeSeparators(defRt.isEmpty() ? defWs : defRt);
        if (!clearedOfflineWork && !offlineConfiguredWork.isEmpty())
            return defShown + u"（默认；已配置目录当前离线："_s + QDir::toNativeSeparators(offlineConfiguredWork) + u"）"_s;
        return defShown + u"（默认）"_s;
    };

    // Scrollable card container (transparent, zero clipped controls even at 150% DPI)
    auto *scroll = new QScrollArea(dlg);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->viewport()->setAutoFillBackground(false);
    auto *cardsHost = new QWidget(scroll);
    cardsHost->setAutoFillBackground(false);
    auto *cardsLay = new QVBoxLayout(cardsHost);
    cardsLay->setContentsMargins(0, 0, 2, 0);
    cardsLay->setSpacing(ap::space::section);

    // Card 1: 外观 (Appearance: Live Theme + Win11 Mica Backdrop)
    auto *appearanceCard = new ap::SettingsCard(u"外观"_s, cardsHost);
    {
        auto *themeGroup = new ap::SegmentedGroup(appearanceCard);
        auto *btnGroup = new QButtonGroup(themeGroup);
        btnGroup->setExclusive(true);

        auto mkThemeBtn = [&](const QString &label, const char *id, ap::Glyph glyph, ap::ThemePreference pref) {
            auto *b = new QPushButton(label, themeGroup);
            b->setObjectName(QString::fromLatin1(id));
            b->setCheckable(true);
            b->setIcon(ap::icon(glyph));
            b->setIconSize(QSize(13, 13));
            b->setChecked(initialTheme == pref);
            btnGroup->addButton(b, int(pref));
            themeGroup->addButton(b);
            connect(b, &QPushButton::clicked, dlg, [pref] { ap::setThemePreference(pref); });
            return b;
        };
        mkThemeBtn(u"跟随系统"_s, "settingsThemeSystem", ap::Glyph::Monitor, ap::ThemePreference::System);
        mkThemeBtn(u"浅色"_s, "settingsThemeLight", ap::Glyph::Sun, ap::ThemePreference::Light);
        mkThemeBtn(u"深色"_s, "settingsThemeDark", ap::Glyph::Moon, ap::ThemePreference::Dark);

        const bool hc = ap::usesSystemPalette();
        themeGroup->setEnabled(!hc);
        appearanceCard->addRow(
            u"主题外观"_s, themeGroup,
            hc ? u"当前系统已开启高对比度模式，自动遵循系统配色"_s
               : u"默认跟随 Windows 深浅色，切换即时全局生效"_s);

        auto *micaSwitch = new QCheckBox(appearanceCard);
        micaSwitch->setObjectName(u"settingsMicaBackdrop"_s);
        micaSwitch->setAccessibleName(u"启用 Windows 11 通透质感（Mica）"_s);
        ap::setToggleSwitch(*micaSwitch);
        const bool micaSupported = ap::supportsMica();
        micaSwitch->setChecked(micaSupported && initialBackdrop == ap::BackdropPreference::Auto);
        micaSwitch->setEnabled(micaSupported);
        connect(micaSwitch, &QCheckBox::toggled, dlg, [](bool checked) {
            ap::setBackdropPreference(checked ? ap::BackdropPreference::Auto : ap::BackdropPreference::Opaque);
        });
        appearanceCard->addRow(
            u"窗口材质"_s, micaSwitch,
            micaSupported ? u"启用 Windows 11 通透质感（Mica），关闭后使用柔和实色"_s
                          : u"当前系统不支持 Win11 Mica 材质，自动使用柔和实色"_s);
    }
    cardsLay->addWidget(appearanceCard);

    // Card 2: 默认输出与备份
    auto *outputCard = new ap::SettingsCard(u"默认输出与备份"_s, cardsHost);
    {
        auto *expLeft = new QWidget(outputCard);
        auto *expLay = new QVBoxLayout(expLeft);
        expLay->setContentsMargins(0, 0, 0, 0);
        expLay->setSpacing(2);
        auto *expTitle = new QLabel(u"默认导出目录"_s, expLeft);
        expTitle->setTextFormat(Qt::PlainText);
        ap::setType(*expTitle, ap::Type::Body);
        auto *expLbl = new ap::ElidedLabel(QDir::toNativeSeparators(pendingExport), Qt::ElideMiddle, expLeft);
        ap::setType(*expLbl, ap::Type::Detail);
        expLay->addWidget(expTitle);
        expLay->addWidget(expLbl);

        auto *expBtn = new QPushButton(u"选择文件夹…"_s, outputCard);
        expBtn->setObjectName(u"defaultFolder"_s);
        expBtn->setAutoDefault(false);
        expBtn->setIcon(ap::icon(ap::Glyph::FolderOpen));
        expBtn->setIconSize(QSize(14, 14));
        ap::setButton(*expBtn, ap::Button::Secondary);
        outputCard->addRow(expLeft, expBtn);
        connect(expBtn, &QPushButton::clicked, dlg, [&, expLbl] {
            const auto dir = pickFolder(pendingExport, dlg);
            if (!self || !dlg || dir.isEmpty()) return;
            pendingExport = dir;
            expLbl->setFullText(QDir::toNativeSeparators(dir));
        });
    }

    auto *keepBox = new QCheckBox(outputCard);
    keepBox->setObjectName(u"defaultBackup"_s);
    keepBox->setAccessibleName(u"替换手机原件时默认在电脑保留原件备份"_s);
    keepBox->setChecked(phoneWritesAvailable && defaultBackup);
    ap::setToggleSwitch(*keepBox);
    QWidget *backupRow = outputCard->addRow(
        u"替换原件时保留本地备份"_s, keepBox,
        u"默认在电脑缓存目录保留原始文件备份，随时可在“历史与备份”中还原"_s);
    if (!phoneWritesAvailable) {
        keepBox->setVisible(false);
        backupRow->setVisible(false);
    }
    cardsLay->addWidget(outputCard);

    // Card 3: 缓存与工作目录
    auto *cacheCard = new ap::SettingsCard(u"缓存与工作目录"_s, cardsHost);
    auto *workLeft = new QWidget(cacheCard);
    auto *workLeftLay = new QVBoxLayout(workLeft);
    workLeftLay->setContentsMargins(0, 0, 0, 0);
    workLeftLay->setSpacing(2);
    auto *workTitle = new QLabel(u"临时工作目录"_s, workLeft);
    workTitle->setTextFormat(Qt::PlainText);
    ap::setType(*workTitle, ap::Type::Body);
    auto *workLbl = new ap::ElidedLabel(workDisplay(), Qt::ElideMiddle, workLeft);
    workLbl->setObjectName(u"settingsWorkDirLabel"_s);
    ap::setType(*workLbl, ap::Type::Detail);
    workLeftLay->addWidget(workTitle);
    workLeftLay->addWidget(workLbl);

    auto *workBtns = new QWidget(cacheCard);
    auto *workBtnLay = new QHBoxLayout(workBtns);
    workBtnLay->setContentsMargins(0, 0, 0, 0);
    workBtnLay->setSpacing(6);
    auto *workBtn = new QPushButton(u"更改工作目录…"_s, workBtns);
    workBtn->setObjectName(u"newWorkFolder"_s);
    workBtn->setAutoDefault(false);
    ap::setButton(*workBtn, ap::Button::Secondary);
    auto *resetWorkBtn = new QPushButton(u"恢复默认"_s, workBtns);
    resetWorkBtn->setObjectName(u"settingsResetWorkFolder"_s);
    resetWorkBtn->setAutoDefault(false);
    ap::setButton(*resetWorkBtn, ap::Button::Quiet);
    resetWorkBtn->setEnabled(!pendingWork.isEmpty() || !offlineConfiguredWork.isEmpty());
    workBtnLay->addWidget(workBtn);
    workBtnLay->addWidget(resetWorkBtn);
    cacheCard->addRow(workLeft, workBtns);

    connect(workBtn, &QPushButton::clicked, dlg, [&, workLbl, resetWorkBtn] {
        const QString blocked = workDirBlocked ? workDirBlocked() : (queue.busy() ? u"队列任务正在运行，请先暂停或等待当前任务完成后再更改缓存目录。"_s : QString{});
        if (!blocked.isEmpty()) {
            phoneshrink::showMessage(dlg, QMessageBox::Information, u"暂不能更改缓存目录"_s, blocked);
            return;
        }
        const auto dir = pickFolder(pendingWork.isEmpty() ? (defRt.isEmpty() ? defWs : defRt) : pendingWork, dlg);
        if (!self || !dlg || dir.isEmpty()) return;
        pendingWork = isDefaultWork(dir) ? QString{} : runtime::canonicalLocalPath(dir);
        clearedOfflineWork = true;
        workLbl->setFullText(workDisplay());
        resetWorkBtn->setEnabled(!pendingWork.isEmpty());
    });
    connect(resetWorkBtn, &QPushButton::clicked, dlg, [&, workLbl, resetWorkBtn] {
        const QString blocked = workDirBlocked ? workDirBlocked() : (queue.busy() ? u"队列任务正在运行，请先暂停或等待当前任务完成后再更改缓存目录。"_s : QString{});
        if (!blocked.isEmpty()) {
            phoneshrink::showMessage(dlg, QMessageBox::Information, u"暂不能更改缓存目录"_s, blocked);
            return;
        }
        pendingWork.clear();
        clearedOfflineWork = true;
        workLbl->setFullText(workDisplay());
        resetWorkBtn->setEnabled(false);
    });

    const auto readCacheBytes = [this] { return cacheTotalBytes ? cacheTotalBytes() : queue.cachedBytes(); };
    auto *cacheLeft = new QWidget(cacheCard);
    auto *cacheLeftLay = new QVBoxLayout(cacheLeft);
    cacheLeftLay->setContentsMargins(0, 0, 0, 0);
    cacheLeftLay->setSpacing(2);
    auto *cacheTitle = new QLabel(u"当前本机缓存"_s, cacheLeft);
    cacheTitle->setTextFormat(Qt::PlainText);
    ap::setType(*cacheTitle, ap::Type::Body);
    auto *cacheLbl = new QLabel(sizeText(readCacheBytes()), cacheLeft);
    cacheLbl->setObjectName(u"settingsCacheSize"_s);
    cacheLbl->setTextFormat(Qt::PlainText);
    ap::setType(*cacheLbl, ap::Type::Detail);
    ap::setTabularNumbers(*cacheLbl);
    cacheLeftLay->addWidget(cacheTitle);
    cacheLeftLay->addWidget(cacheLbl);

    if (openCacheManager) {
        auto *manageCacheBtn = new QPushButton(u"查看与清理…"_s, cacheCard);
        manageCacheBtn->setObjectName(u"settingsManageCache"_s);
        manageCacheBtn->setAutoDefault(false);
        manageCacheBtn->setIcon(ap::icon(ap::Glyph::HardDrive));
        manageCacheBtn->setIconSize(QSize(14, 14));
        ap::setButton(*manageCacheBtn, ap::Button::Secondary);
        cacheCard->addRow(cacheLeft, manageCacheBtn);
        connect(manageCacheBtn, &QPushButton::clicked, dlg, [self, dlg, cacheLbl, workLbl, resetWorkBtn, &pendingWork, workDisplay, readCacheBytes] {
            if (!self || !dlg || !self->openCacheManager) return;
            const QString beforeCustom = self->queue.usingCustomWorkDirectory()
                ? runtime::canonicalLocalPath(self->queue.newWorkDirectory()) : QString{};
            self->openCacheManager(dlg);
            if (self && dlg) {
                const QString afterCustom = self->queue.usingCustomWorkDirectory()
                    ? runtime::canonicalLocalPath(self->queue.newWorkDirectory()) : QString{};
                if (afterCustom.compare(beforeCustom, Qt::CaseInsensitive) != 0) {
                    pendingWork = afterCustom;
                    workLbl->setFullText(workDisplay());
                    resetWorkBtn->setEnabled(!pendingWork.isEmpty());
                }
                cacheLbl->setText(sizeText(readCacheBytes()));
            }
        });
    } else {
        cacheCard->addFullRow(cacheLeft);
    }
    cardsLay->addWidget(cacheCard);
    cardsLay->addStretch(1);

    scroll->setWidget(cardsHost);
    auto syncSettingsScroll = [scroll, cardsHost] {
        if (ap::usesSystemPalette()) {
            scroll->setStyleSheet({});
        } else {
            scroll->setStyleSheet(u"QScrollArea { background: transparent; border: none; }"_s);
            scroll->viewport()->setAutoFillBackground(false);
            cardsHost->setAutoFillBackground(false);
        }
    };
    syncSettingsScroll();
    connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, scroll, syncSettingsScroll);
    shell.body->addWidget(scroll, 1);
    shell.body->addWidget(phoneshrink::makeHairline(dlg));

    auto *saveBtn = new QPushButton(u"保存"_s, dlg);
    saveBtn->setObjectName(u"defaultsSave"_s);
    saveBtn->setAutoDefault(true);
    saveBtn->setDefault(true);
    ap::setButton(*saveBtn, ap::Button::Primary);

    auto *cancelB = new QPushButton(u"取消"_s, dlg);
    cancelB->setAutoDefault(false);
    ap::setButton(*cancelB, ap::Button::Secondary);

    // Windows dialog button order: [保存] [取消]
    shell.body->addLayout(phoneshrink::makeDialogButtonRow(saveBtn, cancelB));

    connect(saveBtn, &QPushButton::clicked, dlg, [&] {
        if (pendingExport.size() > MaxTargetDirectory) {
            phoneshrink::showMessage(dlg, QMessageBox::Warning, u"成品导出目录过长"_s, u"请选择更短的导出目录路径。"_s);
            return;
        }
        if (!writableLocalDirectory(pendingExport)) {
            phoneshrink::showMessage(dlg, QMessageBox::Warning, u"导出目录不可用"_s, u"请选择可写的文件夹。"_s);
            return;
        }
        const QString curCustom = queue.usingCustomWorkDirectory()
            ? runtime::canonicalLocalPath(queue.newWorkDirectory()) : QString{};
        const QString nextCustom = isDefaultWork(pendingWork) ? QString{} : runtime::canonicalLocalPath(pendingWork);
        const bool workChanged = nextCustom.compare(curCustom, Qt::CaseInsensitive) != 0;
        if (workChanged) {
            const QString blocked = workDirBlocked ? workDirBlocked() : (queue.busy() ? u"队列任务正在运行，请先暂停或等待当前任务完成后再更改缓存目录。"_s : QString{});
            if (!blocked.isEmpty()) {
                phoneshrink::showMessage(dlg, QMessageBox::Information, u"暂不能更改缓存目录"_s, blocked);
                return;
            }
            if (const auto err = validateWorkDirectory(nextCustom, queue.workspace(), defaultRuntimeDirectory(), queue.knownWorkDirectories()); !err.isEmpty()) {
                phoneshrink::showMessage(dlg, QMessageBox::Warning, u"工作目录不可用"_s, err);
                return;
            }
            if (!queue.setNewWorkDirectory(nextCustom)) {
                phoneshrink::showMessage(dlg, QMessageBox::Warning, u"工作目录不可用"_s, u"请选择路径较短且可写的文件夹。"_s);
                return;
            }
            offlineConfiguredWork.clear();
        } else if (clearedOfflineWork) {
            offlineConfiguredWork.clear();
        }
        if (!self || !dlg) return;
        defaultFolder = QDir::cleanPath(pendingExport);
        defaultBackup = phoneWritesAvailable && keepBox->isChecked();
        if (workChanged && onWorkDirChanged) onWorkDirChanged();
        savePreferences();
        dlg->accept();
    });
    connect(cancelB, &QPushButton::clicked, dlg, &QDialog::reject);

    const int result = dlg->exec();
    if (!self) return;
    if (result != QDialog::Accepted) {
        ap::setThemePreference(initialTheme);
        ap::setBackdropPreference(initialBackdrop);
    }
}

QString Window::defaultRuntimeDirectory() const {
    if (reviewTools && !reviewTools->workspace.isEmpty()) return runtime::canonicalLocalPath(reviewTools->workspace);
    return runtime::canonicalLocalPath(QFileInfo(queue.workspace()).absolutePath());
}

QString Window::pickFolder(const QString &initial, QWidget *parent) {
    return media::choosePath(parent, localDirectory(initial) ? initial : queue.workspace(), project.isEmpty() ? queue.workspace() : project, media::PathMode::Directory);
}

QString Window::pickFile(const QString &suggestion, const QString &title) {
    if (QGuiApplication::platformName() == u"offscreen"_s)
        return media::choosePath(this, suggestion, project.isEmpty() ? queue.workspace() : project, media::PathMode::SaveFile, title);
    const auto chosen = QFileDialog::getSaveFileName(this, title.isEmpty() ? u"另存文件"_s : title, suggestion, saveFilterFor(suggestion));
    return chosen.isEmpty() ? QString{} : QDir::cleanPath(chosen);
}

void Window::setCacheManager(std::function<qint64()> totalBytes, std::function<void(QWidget *)> openManager,
                             std::function<QString()> blocked, std::function<void()> onChanged) {
    cacheTotalBytes = std::move(totalBytes);
    openCacheManager = std::move(openManager);
    workDirBlocked = std::move(blocked);
    onWorkDirChanged = std::move(onChanged);
}

void Window::loadPreferences() {
    if (preferences.isEmpty()) return;
    QFile f(preferences);
    if (!f.open(QIODevice::ReadOnly)) return;
    const auto o = QJsonDocument::fromJson(f.readAll()).object();
    const auto d = o.contains(u"exportDirectory"_s) ? o[u"exportDirectory"_s].toString() : o[u"folder"_s].toString();
    if (!d.isEmpty()) defaultFolder = d;
    if (o.contains(u"keepBackup"_s)) defaultBackup = phoneWritesAvailable && o[u"keepBackup"_s].toBool(true);
    else if (o.contains(u"backup"_s)) defaultBackup = phoneWritesAvailable && o[u"backup"_s].toBool(true);

    if (o.contains(u"appearanceTheme"_s)) {
        ap::setThemePreference(ap::themePreferenceFromString(o[u"appearanceTheme"_s].toString()));
    }
    if (o.contains(u"appearanceBackdrop"_s)) {
        ap::setBackdropPreference(ap::backdropPreferenceFromString(o[u"appearanceBackdrop"_s].toString()));
    }

    QStringList known;
    for (const auto &v : o[u"knownWorkDirectories"_s].toArray())
        if (const auto s = v.toString(); !s.isEmpty()) known << s;
    const auto w = runtime::canonicalLocalPath(o[u"workDirectory"_s].toString());
    const QString defWs = runtime::canonicalLocalPath(queue.workspace());
    const QString defRt = defaultRuntimeDirectory();
    const bool isDef = w.isEmpty() || w.compare(defWs, Qt::CaseInsensitive) == 0 ||
                       (!defRt.isEmpty() && w.compare(defRt, Qt::CaseInsensitive) == 0);
    if (!isDef) known << w;
    queue.setKnownWorkDirectories(known);
    offlineConfiguredWork.clear();
    if (!isDef) {
        if (validateWorkDirectory(w, queue.workspace(), defRt, queue.knownWorkDirectories()).isEmpty()) {
            queue.setNewWorkDirectory(w);
        } else {
            if (!runtime::driveOnline(w)) offlineConfiguredWork = w;
            queue.setNewWorkDirectory({});
        }
    }
}

void Window::savePreferences() {
    if (preferences.isEmpty()) return;
    QJsonObject o;
    if (QFile in(preferences); in.open(QIODevice::ReadOnly)) o = QJsonDocument::fromJson(in.readAll()).object();
    o[u"folder"_s] = defaultFolder;
    o[u"exportDirectory"_s] = defaultFolder;
    o[u"backup"_s] = defaultBackup;
    o[u"keepBackup"_s] = defaultBackup;
    o[u"appearanceTheme"_s] = ap::themePreferenceToString(ap::themePreference());
    o[u"appearanceBackdrop"_s] = ap::backdropPreferenceToString(ap::backdropPreference());
    if (queue.usingCustomWorkDirectory()) {
        o[u"workDirectory"_s] = queue.newWorkDirectory();
    } else if (!offlineConfiguredWork.isEmpty()) {
        o[u"workDirectory"_s] = offlineConfiguredWork;
    } else {
        o.remove(u"workDirectory"_s);
    }
    QJsonArray knownArr;
    for (const auto &dir : queue.knownWorkDirectories()) knownArr.append(dir);
    if (!knownArr.isEmpty()) o[u"knownWorkDirectories"_s] = knownArr;
    else o.remove(u"knownWorkDirectories"_s);
    QSaveFile out(preferences);
    if (out.open(QIODevice::WriteOnly)) {
        out.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
        out.commit();
    }
}

void Window::cancelImagePreview() { ++imagePreviewToken; if (imagePreviewCancel) *imagePreviewCancel = true; }

void Window::stopReviewPlayer(const QString &jobId) {
    if (!jobId.isEmpty() && jobId != reviewPlayerJobId) return;
    if (reviewPlayer && reviewPlayer->state() != QProcess::NotRunning) {
        stoppingReviewPlayer = true;
        reviewPlayer->kill();
        reviewPlayer->waitForFinished(1000);
        stoppingReviewPlayer = false;
    }
    reviewPlayerJobId.clear();
}

void Window::closeEvent(QCloseEvent *event) {
    cancelImagePreview();
    stopReviewPlayer();
    if (auto *rep = findChild<QDialog *>(u"queueReportWindow"_s)) rep->close();
    if (imageReviewDialog) imageReviewDialog->close();
    QDialog::closeEvent(event);
}

void Window::hideEvent(QHideEvent *event) {
    if (!isMinimized()) { cancelImagePreview(); stopReviewPlayer(); }
    QDialog::hideEvent(event);
}

void Window::notice(const QString &s) { notice(s, ap::Status::Neutral); }

void Window::notice(const QString &s, ap::Status status) {
    messageStatus = status;
    setElidedOrLabelText(message, s);
    if (auto *gi = static_cast<GlyphWidget *>(statusIcon)) {
        const ap::Glyph g = status == ap::Status::Success ? ap::Glyph::CheckCircle
                          : status == ap::Status::Warning ? ap::Glyph::Warning
                          : status == ap::Status::Danger  ? ap::Glyph::AlertCircle
                                                          : ap::Glyph::Info;
        gi->set(g, status);
    }
}

} // namespace phoneshrink::queue
