#include "ui/browser.h"
#include "demo_fixture.h"
#include "ui/gallery.h"
#include "ui/gallery_thumbnails.h"
#include "ui/product.h"
#include "ui/appearance/theme.h"
#include <QApplication>
#include <QAction>
#include <QBuffer>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QScrollArea>
#include <QScreen>
#include <QTableView>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <utility>

using namespace phoneshrink;
namespace {
const QByteArray root = "/storage/emulated/0";
const QByteArray attr = "|1714566896|70|787|81a4|2024-05-01 12:34:56.123456789 +0000";
void require(bool yes, const char *what) { if (!yes) throw std::runtime_error(what); }
template<class Test> bool until(Test ready, int timeout = 5000) {
    QElapsedTimer time;
    time.start();
    do {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        if (ready()) return true;
        QThread::msleep(1);
    } while (time.elapsed() < timeout);
    return false;
}
ToolResult ok(QByteArray out = {}) { return {0, true, false, false, std::move(out), {}}; }
template<class T> T *part(QWidget &w, const char *name) {
    auto *item = w.findChild<T *>(name);
    require(item != nullptr,name);
    return item;
}
void pressCard(QListView &grid, int row) {
    const auto index = grid.model()->index(row,0);
    require(index.isValid(), "card exists");
    grid.scrollTo(index);
    require(until([&] { return grid.viewport()->rect().contains(grid.visualRect(index).center()) &&
        grid.indexAt(grid.visualRect(index).center()) == index; }), "card is in the visible grid");
    const QPoint p = grid.visualRect(index).center(), global = grid.viewport()->mapToGlobal(p);
    for (const auto type : {QEvent::MouseButtonPress,QEvent::MouseButtonRelease}) {
        QMouseEvent event(type,p,global,Qt::LeftButton,
            type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton,Qt::NoModifier);
        QApplication::sendEvent(grid.viewport(),&event);
    }
}
int folderRow(QListView &grid, const QByteArray &path) {
    for (int i = 0; i < grid.model()->rowCount(); ++i)
        if (grid.model()->index(i,0).data(Qt::UserRole).toByteArray() == path) return i;
    return -1;
}

struct Wire {
    QVector<QByteArray> paths, stats;
    QByteArray bytes;
    void add(QByteArray path, QByteArray attrs) {
        paths.append(std::move(path));
        stats.append(std::move(attrs));
        if (paths.size() == 128) flush();
    }
    void flush() {
        if (paths.isEmpty()) return;
        bytes += QByteArray::number(paths.size()) + '\0';
        for (const auto &path : paths) bytes += path + '\0';
        for (qsizetype i = 0; i < stats.size(); ++i) bytes += stats[i] + (i + 1 == stats.size() ? '\0' : '\n');
        paths.clear();
        stats.clear();
    }
};
struct Fixture {
    struct CommandCall { QByteArray script; DeviceRef device; Command::Done done; Command::Chunk chunk; bool cancelled = false; };
    std::shared_ptr<CommandCall> active;
    int binds = 0, scans = 0;
    VideoLibrary::Read reader() {
        return [this](const DeviceRef &device, const QByteArray &script, int, Command::Done done, Command::Chunk chunk) {
            active = std::make_shared<CommandCall>(CommandCall{script, device, std::move(done), std::move(chunk)});
            if (script.isEmpty()) ++binds;
            if (active->chunk) ++scans;
            return [call = active] { call->cancelled = true; };
        };
    }
    std::shared_ptr<CommandCall> bound() {
        require(bool(active), "bind must start a command");
        auto call = active;
        if (call->script.isEmpty()) {
            call->done(ok("cmd\nshell_v2\n"));
            require(active != call && !active->chunk && active->script == sharedRootCommand(), "raw root probe");
            call = active;
        } else {
            require(!call->chunk && call->script == sharedRootCommand(), "cached features jumps directly to root probe");
        }
        call->done(ok(root + '\0' + "4096|1714566896|70|2|41ff|stamp" + '\0'));
        require(active != call && active->chunk && active->script == libraryScanCommand(root,std::nullopt), "one mixed metadata scan");
        return active;
    }
};

void folderRefresh(RunPaths paths,QJsonObject &report,const QString &output) {
    const auto parent=root+"/DCIM/相册 '测试'", sibling=root+"/Movies", child=parent+"/子夹";
    const auto keep=parent+"/keep.mp4", removed=parent+"/old.mp4", added=parent+"/new.mp4";
    const auto photo=parent+"/old.jpg", replacement=parent+"/新图.png";
    const auto siblingFile=sibling+"/other.mp4", childFile=child+"/child.mp4";
    Fixture wire;
    Browser window(paths);
    window.startLibrary(std::make_unique<VideoLibrary>(wire.reader()));
    window.resize(1240,730);
    window.show();
    auto &adb=window.readService();
    adb.devices={{"folder-refresh-session","folder-refresh-fixture",1,Connection::Ready,"合成 USB"}};
    emit adb.changed();
    const auto send=[](const auto &call,const QVector<QPair<QByteArray,QByteArray>> &rows,ToolResult result) {
        Wire body;
        for (const auto &r:rows) body.add(r.first,r.second);
        body.flush();
        for (qsizetype i=0;i<body.bytes.size();i+=19) call->chunk(body.bytes.mid(i,19));
        call->done(std::move(result));
    };
    send(wire.bound(),{{keep,"9"+attr},{removed,"7"+attr},{photo,"6"+attr},{siblingFile,"3"+attr},{childFile,"2"+attr}},ok());
    auto *index=window.videoLibrary();
    require(until([&]{return !window.scanning() && window.folders()==3;}),"complete baseline with sibling and nested folder");
    const auto token=index->state().token;
    const auto siblingBefore=index->files().value(siblingFile);
    const auto childBefore=index->files().value(childFile);
    const auto old=index->files().value(removed);
    auto *folders=part<QListView>(window,"folderCards");
    auto *cards=part<QListView>(window,"videoCards");
    auto *refresh=part<QPushButton>(window,"reload");
    auto *status=part<QLabel>(window,"galleryStatus");
    const auto open=[&](int count) {
        pressCard(*folders,folderRow(*folders,parent));
        require(until([&]{return !window.catalog()->updating() && cards->model()->rowCount()==count;}),"current folder rows visible");
        require(window.directory()==parent && refresh->text()=="刷新文件夹","folder refresh label and scope");
    };
    open(2);
    const auto idOf=[&](const QByteArray &path) {
        const auto *model=window.catalog();
        for (int i=0;i<model->rowCount();++i) if (model->entry(model->idAt(i)).key()==path) return model->idAt(i);
        return -1;
    };
    const auto preservedId=idOf(keep);
    const auto keepIndex=window.catalog()->index(window.catalog()->rowFor(preservedId),0);
    cards->selectionModel()->select(keepIndex,QItemSelectionModel::Select);
    refresh->click();
    const auto command=libraryFolderCommand(parent,70);
    require(wire.active->script==command && wire.binds==1 && wire.scans==2 && command.contains("-maxdepth 1"),
        "one nonrecursive read of the exact folder; no rebind");
    send(wire.active,{{keep,"9"+attr},{added,"15"+attr},{replacement,"11"+attr}},ok());
    require(until([&]{return !window.scanning() && !window.catalog()->updating() && idOf(added)>=0 &&
        status->text()=="当前文件夹已刷新";}),"new files published without leaving the folder");
    require(idOf(removed)<0 && idOf(keep)==preservedId && cards->selectionModel()->isSelected(
        window.catalog()->index(window.catalog()->rowFor(preservedId),0)),"deleted row removed and unchanged selection kept");
    require(index->state().token==token && index->fresh(token,{siblingBefore,childBefore}) &&
        !index->fresh(token,{old}),"other cached folders and generation stay unchanged");
    if (!output.isEmpty()) require(window.grab().save(output+"/ADB-当前文件夹.png"),"ADB refreshed folder screenshot");

    part<QPushButton>(window,"mediaImage")->click();
    open(1);
    require(idOf(replacement)>=0 && idOf(photo)<0,"video refresh also reconciled the hidden image projection");
    refresh->click();
    require(wire.active->script==command,"image page requests the same nonrecursive folder read");
    auto failure=ok(); failure.code=1; failure.err="find: Permission denied";
    send(wire.active,{{parent+"/partial.jpg","57"+attr}},failure);
    require(!window.scanning() && idOf(parent+"/partial.jpg")>=0 && idOf(replacement)>=0 && status->text().contains("保留原列表"),
        "P1-2: partial folder refresh merges valid rows without deleting existing cached files");
    refresh->click();
    wire.active->chunk("bad-protocol-frame");
    wire.active->done(ok());
    require(!window.scanning() && idOf(parent+"/partial.jpg")>=0 && status->text().contains("保留原列表"),
        "protocol error leaves cache intact");
    refresh->click();
    auto cancelled=wire.active;
    part<QPushButton>(window,"stop")->click();
    send(cancelled,{},ok());
    require(cancelled->cancelled && !window.scanning() && idOf(parent+"/partial.jpg")>=0,"late cancellation reply cannot erase the list");
    refresh->click();
    send(wire.active,{},ok());
    require(window.directory()==parent && window.catalog()->rowCount()==0 && window.folders()==0 && refresh->isEnabled(),
        "successful empty folder keeps the page but removes rows and directory card");
    part<QPushButton>(window,"mediaVideo")->click();
    require(until([&]{return !window.catalog()->updating() && window.catalog()->rowCount()==0;}) &&
        window.directory()==parent && window.folders()==2,"other video folder cards still present after returning to empty folder");
    part<QPushButton>(window,"galleryBack")->click();
    require(refresh->text()=="刷新媒体库","home still offers an explicit full refresh");
    refresh->click();
    require(wire.binds==1 && wire.active->script==sharedRootCommand(),"home full refresh reuses cached features on the same device link");
    report["folderRefresh"]=QJsonObject{{"mixedProjection",true},{"nonrecursive",true},{"selectionPreserved",true},
        {"unrelatedFolderUnchanged",true},{"partialAndCancelledRetainCache",true},{"fullRefreshAtHome",true}};
}


void synthetic(const RunPaths &paths, QJsonObject &report, const QString &output) {
    Fixture wire;
    auto injected = std::make_unique<VideoLibrary>(wire.reader());
    auto *index = injected.get();
    Browser window(paths);
    window.show();
    window.startLibrary(std::move(injected));
    auto &adb = window.readService();
    require(!adb.active(), "fixtures must not start USB");
    const auto devices = [&adb](QVector<DeviceRef> list) { adb.devices = std::move(list); emit adb.changed(); };
    DeviceRef a{"session", "A", 1, Connection::Ready, "Synthetic A"};
    DeviceRef b{"session", "B", 2, Connection::Unauthorized, "Synthetic B"};
    devices({a,b});
    require(index->state().phase == ScanPhase::ChooseDevice && wire.binds == 0, "multiple devices must not auto-select");
    window.findChild<QComboBox *>("devices")->setCurrentIndex(1);
    require(index->state().phase == ScanPhase::Unauthorized && wire.binds == 0, "authorization gate");
    b.state = Connection::Ready;
    devices({a,b});
    const auto command = wire.bound();
    devices({b,a});
    require(wire.binds == 1 && wire.scans == 1 && index->selectedRow() == 0, "reordered polling does not rescan");
    const auto one = root + "/Download/Telegram", other = root + "/Movies/Telegram";
    const auto nested = one + "/深い";
    const auto special = one + "/中文 日本語 & 'e\u0301'\n\r.mp4";
    const auto nfc = one + "/中文 日本語 & 'é'\n\r.mp4";
    const auto deleted = one + "/missing.mp4";
    Wire small;
    small.add(special, "9" + attr);
    small.add(nfc, "8" + attr);
    small.add(one + "/B.MP4", "10" + attr);
    small.add(one + "/b.mp4", "11" + attr);
    small.add(other + "/b.mp4", "6" + attr);
    small.add(nested + "/clip.mkv", "5" + attr);
    small.add(root + "/散片.mp4", "4" + attr);
    small.add(deleted, {}); // Listed by find; gone at stat.
    small.add(root + "/Android/data/example/private.mp4", "9" + attr);
    auto site = attr;
    site.replace("|70|","|71|");
    small.add(root + "/split-volume/example.mp4", "7" + site);
    small.flush();
    const auto body = small.bytes;
    for (qsizetype n = 0; n < body.size(); n += 17) command->chunk(body.mid(n,17));
    require(until([&] { return index->files().size() == 7; }), "incremental exact records before EOF");
    const auto initial = index->state().token;
    const auto snapshot = index->filesIn(one);
    require(snapshot.size() == 4 && index->fresh(initial, snapshot) && index->files().contains(special) &&
            index->files().contains(nfc) && !index->files().contains(deleted) && !index->groups().contains(root + "/Download") &&
            index->groups()[one].bytes == 38 && index->groups()[other].bytes == 6 &&
            index->groups()[nested].bytes == 5 && index->groups()[root].bytes == 4, "exact parent paths, sums, deletion and case");
    auto *folders = part<QListView>(window,"folderCards");
    auto *table = part<QListView>(window,"videoCards");
    auto *stop = window.findChild<QPushButton *>("stop");
    require(folders->model()->rowCount() == 4 && folderRow(*folders,one) == 0 &&
            folderRow(*folders,root) == 3 && stop->isEnabled(), "live group projection, total-size order");
    pressCard(*folders, folderRow(*folders,one));
    require(until([&] { return table->model()->rowCount() == 4 && !window.catalog()->updating(); }) &&
            wire.scans == 1, "direct-folder view uses existing index");
    auto denied = ok();
    denied.code = 1;
    denied.err = "find: Permission denied\r\n";
    command->done(std::move(denied));
    require(until([&] { return index->state().phase == ScanPhase::Partial; }) &&
            index->state().issue == ScanIssue::Permission && index->state().omitted == 3,
            "denied, vanished or out-of-scope results");
    devices({a});
    require(index->state().phase == ScanPhase::Disconnected && index->files().size() == 7 &&
            !index->fresh(initial,snapshot) && wire.scans == 1, "unplug keeps snapshot but does not jump devices");
    b.transportId = 6;
    devices({a,b});
    const auto replug = wire.bound();
    command->chunk(body);
    command->done(ok());
    QApplication::processEvents();
    require(index->files().isEmpty() && index->state().token != initial && !index->fresh(initial, snapshot),
            "reconnect starts a new scan; ignores old callbacks");
    replug->done(ok());
    require(until([&] { return index->state().phase == ScanPhase::Empty; }), "empty library is distinct from partial");

    Wire big;
    const auto dirA = demoFixture::firstDirectory(root), dirB = demoFixture::secondDirectory(root);
    quint64 bytesA = 0, bytesB = 0;
    for (int n = 0; n < demoFixture::clipCount; ++n) {
        const auto bytes = demoFixture::clipBytes(n);
        (n % 2 ? bytesB : bytesA) += bytes;
        big.add(demoFixture::clipPath(n % 2 ? dirB : dirA, n), QByteArray::number(bytes) + attr);
    }
    big.add(demoFixture::clipPath(dirA, 0), "777" + attr);
    big.add(demoFixture::clipPath(dirB, 1), QByteArray::number(demoFixture::clipBytes(1)) + attr);
    big.flush();
    const auto armored = big.bytes;
    report["encodedFixtureBytes"] = armored.size();
    QElapsedTimer clock;
    clock.start();
    index->refresh();
    auto bulk = wire.bound();
    bulk->chunk(armored.left(32768));
    require(until([&] { return folders->model()->rowCount() == 2 && index->files().size() >= 128; }), "first 100k batch appears");
    report["firstBatchMs"] = clock.elapsed();
    report["firstBatchRows"] = index->files().size();
    pressCard(*folders,folderRow(*folders,dirA));
    require(until([&] { return table->isVisible() && table->model()->rowCount() >= 60; }),"first batch visible in folder");
    pressCard(*table,55);
    require(table->selectionModel()->hasSelection() && table->verticalScrollBar()->value() > 0,
        "gallery accepts scrolling and selection while scanning");
    stop->click();
    bulk->chunk(armored.mid(32768));
    bulk->done(ok());
    require(index->state().phase == ScanPhase::Cancelled && bulk->cancelled &&
            index->files().size() == report["firstBatchRows"].toInt() &&
            index->fresh(index->state().token,index->filesIn(dirA)), "cancel keeps usable partial results");
    report["cancelRetainedRows"] = index->files().size();

    clock.restart();
    index->refresh();
    bulk = wire.bound();
    int turns = 0;
    qsizetype offset = 0;
    QTimer producer;
    producer.setInterval(1);
    QObject::connect(&producer, &QTimer::timeout, &window, [&] {
        ++turns;
        bulk->chunk(armored.mid(offset, 96 * 1024));
        offset += 96 * 1024;
        if (offset >= armored.size()) { producer.stop(); bulk->done(ok()); }
    });
    producer.start();
    require(until([&] { return !window.scanning(); }, 15000), "100k scan finishes");
    require(index->state().phase == ScanPhase::Complete && index->files().size() == demoFixture::clipCount &&
            window.catalog()->count() == demoFixture::clipCount && index->groups().size() == 2 &&
            index->groups()[dirA].items == 50000 && index->groups()[dirB].items == 50000 &&
            index->groups()[dirA].bytes == bytesA - demoFixture::clipBytes(0) + 777 &&
            index->groups()[dirB].bytes == bytesB &&
            index->files()[demoFixture::clipPath(dirA, 0)].bytes == 777, "100k dedup, revised stat and counts");
    report["totalMs"] = clock.elapsed();
    report["videoRows"] = index->files().size();
    report["eventLoopProducerTurns"] = turns;
    pressCard(*folders,folderRow(*folders,dirA));
    require(until([&] { return table->isVisible() && !window.catalog()->updating() &&
        table->model()->rowCount() == 50000 && table->visualRect(table->model()->index(49000,0)).isValid(); }),
        "50k cards lay out through a single virtualized view");
    pressCard(*table,49000);
    pressCard(*table,49001);
    const auto *selection = table->selectionModel();
    require(selection->isSelected(table->model()->index(49000,0)) &&
        selection->isSelected(table->model()->index(49001,0)),"deep scroll and multi-select in the large folder");
    report["deepSelectedCards"] = 2;
    report["largeFolderCardRows"] = table->model()->rowCount();
    part<QPushButton>(window,"galleryBack")->click();
    if (!output.isEmpty()) {
        require(until([&] { return !window.catalog()->updating(); }), "updated projection settles");
        require(window.grab().save(QDir(output).filePath("synthetic-index.png")), "synthetic UI capture");
    }

    window.findChild<QComboBox *>("devices")->setCurrentIndex(0);
    auto active = wire.bound();
    active->done(ToolResult{-1, false, false, true, {}, {}});
    require(until([&] { return index->state().phase == ScanPhase::Timeout; }) &&
            index->files().isEmpty() && index->state().token.device == a, "explicit switch and timeout");
    // A standalone initial single device opens exactly one round.
    Fixture single;
    VideoLibrary lone(single.reader());
    lone.updateDevices({a});
    lone.updateDevices({a});
    require(single.binds == 1 && lone.selectedRow() == 0, "single connected device is automatic");

    // R6-03: Leading multiline Permission denied (>16 KiB) + trailing adb: error: closed must classify as Disconnected.
    auto scanCall = single.bound();
    QByteArray noisyDisconnect;
    for (int i = 0; i < 400; ++i)
        noisyDisconnect += "find: /storage/emulated/0/Private/dir: Permission denied\r\n";
    noisyDisconnect += "adb: error: closed\r\n";
    scanCall->done(ToolResult{1, true, false, false, {}, noisyDisconnect});
    require(until([&] { return lone.state().phase == ScanPhase::Disconnected; }),
            "VideoLibrary must classify multiline Permission denied + trailing adb: error: closed as Disconnected");

    // P2-1 + P1-3: bindRoots ignores internal system volumes (/storage/enc_emulated, /storage/knox-emulated),
    // and inspectReplacement preserves entries on link loss or permission errors while deleting only on confirmed missing (20/21/22).
    {
        Fixture guardWire;
        VideoLibrary guardLib(guardWire.reader());
        guardLib.updateDevices({a});
        require(bool(guardWire.active) && guardWire.active->script.isEmpty(), "bind features");
        guardWire.active->done(ok("shell_v2\n"));
        require(guardWire.active->script == sharedRootCommand(), "root probe");
        QByteArray rootsOut = root + '\0' + "4096|1714566896|70|2|41ff|stamp" + '\0'
            + "/storage/enc_emulated" + '\0' + "unknown" + '\0'
            + "/storage/knox-emulated" + '\0' + "unreadable" + '\0'
            + "/storage/usbotg" + '\0' + "unknown" + '\0'
            + "/storage/sdcard1" + '\0' + "unknown" + '\0'
            + "/storage/.android_secure" + '\0' + "unreadable" + '\0';
        guardWire.active->done(ok(rootsOut));
        require(guardWire.active->script == libraryScanCommand(root, std::nullopt), "scan primary root");
        const QByteArray keepPath = root + "/DCIM/keep.mp4";
        Wire w; w.add(keepPath, "500" + attr); w.flush();
        guardWire.active->chunk(w.bytes);
        guardWire.active->done(ok());
        require(guardLib.state().phase == ScanPhase::Complete && guardLib.files().contains(keepPath),
                "F1: internal & unmounted OEM placeholder volumes (/storage/usbotg, sdcard1, .android_secure) ignored without Partial");

        // F1: inspectReplacement retains pending on timeout/link-loss, resets job.id on disconnect, and incremental insert works!
        const auto obs = guardLib.files().value(keepPath);
        guardLib.refreshReplaced(MediaKind::Video, a, obs);
        require(guardWire.active->script == inspectCommand(keepPath), "inspect replacement");
        guardWire.active->done(ToolResult{-1, false, false, true, {}, {}});
        require(guardLib.files().contains(keepPath) && guardLib.state().staleItems == 1,
                "F1: timeout during inspectReplacement keeps entry and retains pending for retry");

        guardLib.refreshReplaced(MediaKind::Video, a, obs);
        require(guardWire.active->script == inspectCommand(keepPath), "inspect replacement 2");
        guardWire.active->done(ToolResult{1, true, false, false, {}, "adb.exe: error: closed\r\n"});
        require(guardLib.files().contains(keepPath) && guardLib.state().staleItems == 1,
                "P1-3 + F1: ADB link loss during inspectReplacement keeps entry and pending");

        guardLib.refreshReplaced(MediaKind::Video, a, obs);
        guardWire.active->done(ToolResult{22, true, false, false, {}, "stat: Permission denied\r\n"});
        require(guardLib.files().contains(keepPath), "P1-3: permission denied during inspectReplacement must NOT delete entry");

        guardLib.refreshReplaced(MediaKind::Video, a, obs);
        guardWire.active->done(ToolResult{22, true, false, false, {}, {}});
        require(!guardLib.files().contains(keepPath), "P1-3: confirmed missing (exit 22 without link/permission error) removes entry");

        // F1: applyObserved & refreshPath incrementally insert new files into gallery index!
        const QByteArray addedPath = root + "/DCIM/new-copy.mp4";
        FileObservation addedObs{root, addedPath, 333, 70, 901, 1714566999, "2024-05-01 12:36:39 +0000", false};
        guardLib.applyObserved(MediaKind::Video, a, addedObs);
        require(guardLib.files().contains(addedPath) && guardLib.files().value(addedPath).bytes == 333,
                "F1: applyObserved inserts newly written file directly into VideoLibrary");

        const QByteArray probedPath = root + "/DCIM/probed-copy.mp4";
        guardLib.refreshPath(MediaKind::Video, a, root, probedPath);
        require(guardWire.active->script == inspectCommand(probedPath), "F1: refreshPath dispatches inspectCommand");
        guardWire.active->done(ok("444|1714567000|70|902|81a4|2024-05-01 12:36:40 +0000\n"));
        require(guardLib.files().contains(probedPath) && guardLib.files().value(probedPath).bytes == 444,
                "F1: refreshPath inserts newly probed file into VideoLibrary");
    }
}

} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    appearance::install(app, appearance::Mode::Automatic);
    auto paths = RunPaths::locate();
    QTemporaryDir runtime;
    if (!runtime.isValid()) return 2;
    paths.work = runtime.path();
    paths.adbHome = paths.work + "/runtime/unused-adb";
    for (const auto *dir : {"runtime", "tmp", "home"})
        if (!QDir(paths.work).mkdir(dir)) return 2;
    QJsonObject report{{"kind", "synthetic wire + local Qt Widgets"}};
    int status = 0;
    try {
        synthetic(paths, report, {});
        folderRefresh(paths, report, {});
        report["result"] = "pass";
    } catch (const std::exception &e) {
        report["result"] = "failed";
        report["detail"] = e.what();
        status = 1;
    }
    const auto json = QJsonDocument(report).toJson();
    std::fputs(json.constData(), stdout);
    return status;
}
