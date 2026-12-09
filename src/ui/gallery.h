#pragma once
#include "catalog/library.h"
#include <QImage>
#include <QLabel>
#include <QTimer>
#include <QWidget>
#include <functional>

class QComboBox;
class QHBoxLayout;
class QLineEdit;
class QListView;
class QPushButton;
class QStackedLayout;

namespace phoneshrink {
namespace appearance {
class SegmentedGroup;
class Spinner;
}
template<class> struct TestAccess;
class CatalogModel;
struct CatalogRow;
class FolderCards;
class FolderOrder;

class ElidedLabel final : public QLabel {
public:
    using QLabel::QLabel;
    void setFullText(const QString &text);
protected:
    void resizeEvent(QResizeEvent *event) override;
private:
    void fit();
    QString full;
};

struct ThumbnailState {
    QImage image;
    bool failed = false;
};

class Gallery final : public QWidget {
    Q_OBJECT
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    explicit Gallery(CatalogModel &, QWidget *parent = nullptr);
    enum class Page { Home, Folder, SearchVideos };
    struct View {
        Page page = Page::Home;
        QByteArray directory;
        QString query, folderTitle;
        int groupPosition = 0, returnPosition = -1, homePosition = 0;
    };

    Page page() const { return current; }
    MediaKind mediaKind() const { return kind; }
    QByteArray parentPath() const { return directory; }
    QString query() const { return effectiveQuery; }
    qsizetype folderCount() const;
    void setMediaKind(MediaKind);
    QListView *videoView() const { return videos; }
    QLineEdit *searchField() const { return search; }
    QPushButton *backButton() const { return back; }
    void reset();
    View captureView() const;
    void restoreView(const View &);
    void upsert(const BoundRoot &, const QVector<DirectoryGroup> &);
    void updateState(const LibraryState &, const QString &status, bool scanning, bool filtering);
    void installToolbar(QHBoxLayout &location, QHBoxLayout &tools);
    void setSearchAvailable(bool available);
    void setModeSwitchEnabled(bool enabled);
    void installFilters(QList<QWidget *>);
    void installScanControls(QPushButton *refresh, QPushButton *stop);
    void setThumbnailLookup(std::function<ThumbnailState(const CatalogRow &)> lookup);
    void repaintThumbnails();
    QVector<int> visibleRows() const;
    QVector<QByteArray> visibleMediaKeys() const;
signals:
    void contextChanged();
    void mediaKindRequested(MediaKind);
private:
    void showPage(Page, QByteArray parent = {}, QString previousTitle = {});
    void applySearchQuery();
    void updateCopy();
    void applyTheme();

    CatalogModel &catalog;
    FolderCards *folders;
    FolderOrder *orderedFolders;
    QListView *groups, *videos;
    QLineEdit *search;
    QTimer searchTimer;
    QHBoxLayout *context, *controls;
    appearance::SegmentedGroup *modeGroup = nullptr, *searchScopeGroup = nullptr;
    appearance::Spinner *scanSpinner = nullptr, *emptySpinner = nullptr;
    QPushButton *back, *folderResults, *videoResults, *videoMode, *imageMode;
    QLabel *locationText, *caption, *statusLine, *empty, *emptyHelp;
    ElidedLabel *heading;
    QComboBox *folderSort, *videoSort;
    QStackedLayout *surface;
    QWidget *emptyPage, *filters, *emptyArt = nullptr, *statusWarnIcon = nullptr;
    QByteArray directory;
    QString folderTitle, effectiveQuery;
    Page current = Page::Home;
    MediaKind kind = MediaKind::Video;
    bool scanning = false, filtering = false, searchAvailable = false, statusWarning = false;
    ScanPhase phase = ScanPhase::Waiting;
    int folderScroll = 0, returnScroll = -1;
    std::function<ThumbnailState(const CatalogRow &)> thumbnailLookup;
};
}
