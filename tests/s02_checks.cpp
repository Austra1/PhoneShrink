#include "queue/files.h"
#include "queue/queue.h"
#include "queue/store.h"
#include "runtime/local_path.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <qt_windows.h>
#include <sqlite3.h>
#include <winioctl.h>
#include <cstdio>
#include <stdexcept>
#include <thread>

using namespace phoneshrink;
using namespace phoneshrink::queue;
using namespace Qt::StringLiterals;

namespace {
void require(bool ok, const char *msg) {
    if (!ok) throw std::runtime_error(msg);
}

QByteArray readAll(const QString &path) {
    QFile f(runtime::fileApiPath(path));
    require(f.open(QIODevice::ReadOnly), "open file for read");
    return f.readAll();
}

void writeFile(const QString &path, QByteArrayView bytes) {
    QFile f(runtime::fileApiPath(path));
    require(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes.data(), bytes.size()) == bytes.size(),
            "write fixture file");
}

class Junction {
public:
    Junction(const QString &path, const QString &target) : path(path) {
        const auto print = QDir::toNativeSeparators(target);
        const auto substitute = QStringLiteral(R"(\??\)") + print;
        struct {
            DWORD tag;
            WORD length, reserved, substituteOffset, substituteLength, printOffset, printLength;
            wchar_t names[2 * MAX_PATH];
        } data{};
        const auto total = (substitute.size() + print.size() + 2) * sizeof(wchar_t);
        require(total <= sizeof(data.names) && QDir().mkdir(path), "create junction dir");
        data.tag = IO_REPARSE_TAG_MOUNT_POINT;
        data.substituteLength = WORD(substitute.size() * sizeof(wchar_t));
        data.printOffset = WORD(data.substituteLength + sizeof(wchar_t));
        data.printLength = WORD(print.size() * sizeof(wchar_t));
        data.length = WORD(8 + total);
        substitute.toWCharArray(data.names);
        print.toWCharArray(data.names + substitute.size() + 1);
        const HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(path).utf16()),
                                     GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        DWORD ignored = 0;
        const bool ok = h != INVALID_HANDLE_VALUE &&
                        DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &data, data.length + 8, nullptr, 0, &ignored, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!ok) QDir().rmdir(path);
        require(ok, "set junction reparse point");
    }
    ~Junction() { QDir().rmdir(path); }
private:
    QString path;
};

Job sampleJob(const QString &id, const QString &target, State state) {
    Job j;
    j.id = id;
    j.kind = MediaKind::Video;
    j.mode = OutputMode::Computer;
    j.state = state;
    j.draft = (state == State::Queued);
    j.created = 1715000000;
    j.device = {u"sess-1"_s, "SERIAL123", 1, Connection::Ready, u"Pixel"_s};
    j.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/sample.mp4", 4096, 7, 42, 1715000000, "1715000000", false};
    j.target = target;
    return j;
}

void checkStateMachine() {
    // Hard gate: State enum <= 8 states.
    static_assert(int(State::Cancelled) + 1 <= 8, "State enum must have <= 8 states");
    require(int(State::Queued) == 0 && int(State::Cancelled) == 7, "8-state enum layout");
    require(modeText(OutputMode::Computer) == u"保存到电脑"_s, "Computer mode text");
    require(modeText(OutputMode::PhoneCopy) == u"保存副本到手机原目录"_s, "PhoneCopy mode text");
    require(modeText(OutputMode::PhoneReplace) == u"替换手机原件"_s, "PhoneReplace mode text");

    Job j = sampleJob(freshId(), u"C:/tmp/out.mp4"_s, State::Completed);
    j.detail = u"done"_s;
    const auto bytes = QJsonDocument(j.json()).toJson(QJsonDocument::Compact);
    auto obj = QJsonDocument::fromJson(bytes).object();
    obj[u"futureUnknownField"_s] = u"ignored-safely"_s;
    const auto parsed = Job::read(QJsonDocument(obj).toJson(QJsonDocument::Compact));
    require(parsed.has_value() && parsed->id == j.id && parsed->state == State::Completed && parsed->mode == OutputMode::Computer,
            "Job round-trip ignores unknown future JSON keys");

    // F2 P1: adbResult.path serialization round-trip + backward-compatible fallback + .jpe format recognition.
    {
        Job x = sampleJob(freshId(), {}, State::Completed);
        x.mode = OutputMode::PhoneReplace;
        x.source.path = "/storage/emulated/0/DCIM/Camera/clip.mov";
        auto resObs = x.source;
        resObs.path = "/storage/emulated/0/DCIM/Camera/clip.mp4";
        resObs.bytes = 2048;
        resObs.inode = 999;
        x.adbResult = resObs;
        const auto raw = QJsonDocument(x.json()).toJson(QJsonDocument::Compact);
        const auto rt = Job::read(raw);
        require(rt && rt->adbResult && rt->adbResult->path == resObs.path && rt->adbResult->bytes == 2048,
                "F2 Job::json/read round-trips adbResult.path and adbResult.bytes");

        // Legacy JSON without adbResult.path falls back to source.path.
        auto legacyObj = QJsonDocument::fromJson(raw).object();
        auto resObj = legacyObj[u"adbResult"_s].toObject();
        resObj.remove(u"path"_s);
        legacyObj[u"adbResult"_s] = resObj;
        const auto rtLegacy = Job::read(QJsonDocument(legacyObj).toJson(QJsonDocument::Compact));
        require(rtLegacy && rtLegacy->adbResult && rtLegacy->adbResult->path == x.source.path,
                "F2 Job::read backward-compat falls back adbResult.path to source.path");

        require(imageFormat("/DCIM/pic.jpe") == image::Format::Jpeg &&
                imageFormat("/DCIM/pic.JPE") == image::Format::Jpeg &&
                imagePathFormat("/DCIM/pic.jpe") == image::Format::Jpeg,
                "F2 imageFormat/imagePathFormat recognize .jpe extension");
    }
}

void checkSqliteResilience(const QString &root) {
    const auto storeDir = root + u"/queue-wal"_s;
    require(QDir().mkpath(storeDir), "mkpath storeDir");
    const auto id1 = freshId(), id2 = freshId(), id3 = freshId();
    {
        Store store(storeDir);
        require(store.open(), "open WAL store");
        const auto j1 = sampleJob(id1, root + u"/a.mp4"_s, State::Queued);
        const auto j2 = sampleJob(id2, root + u"/b.mp4"_s, State::Completed);
        const auto j3 = sampleJob(id3, root + u"/c.mp4"_s, State::Failed);
        require(store.write({j1, j2, j3}), "write 3 valid jobs");
        require(store.remove(id3), "Store::remove deletes single job");
    }

    // Verify WAL mode and inject 1 corrupt row directly into SQLite!
    sqlite3 *db = nullptr;
    const auto dbPath = (storeDir + u"/queue.sqlite"_s).toUtf8();
    require(sqlite3_open(dbPath.constData(), &db) == SQLITE_OK, "raw sqlite open");
    sqlite3_stmt *pragma = nullptr;
    require(sqlite3_prepare_v2(db, "PRAGMA journal_mode;", -1, &pragma, nullptr) == SQLITE_OK &&
            sqlite3_step(pragma) == SQLITE_ROW, "query journal_mode");
    const QString mode = QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(pragma, 0))).toLower();
    sqlite3_finalize(pragma);
    require(mode == u"wal"_s, "Store uses WAL journal_mode");

    require(sqlite3_exec(db, "INSERT INTO jobs(id, payload) VALUES('corrupt-row-id', '{not valid json!!!');",
                         nullptr, nullptr, nullptr) == SQLITE_OK, "inject malformed row");
    sqlite3_close(db);

    // Hard gate: Store::load() must skip the 1 corrupt row and cleanly load the remaining 2 valid jobs!
    {
        Store reopened(storeDir);
        require(reopened.open(), "reopen store with corrupt row");
        const auto loaded = reopened.load();
        require(reopened.error.isEmpty(), "corrupt row must not set fatal Store error");
        require(loaded.size() == 2, "remaining 2 valid jobs loaded cleanly");
        require(reopened.corruptIds.size() == 1 && reopened.corruptIds.first() == u"corrupt-row-id"_s,
                "corrupt row id recorded in corruptIds");
        require((loaded[0].id == id1 && loaded[1].id == id2) || (loaded[0].id == id2 && loaded[1].id == id1),
                "valid job ids preserved");
    }

    // H2 P0-6: Queue must protect corruptIds backup dirs during sweepOrphanAttempts() while sweeping true orphans.
    struct NullSrc final : Source {
        bool current(const DeviceRef &) const override { return false; }
        void pull(const Job &, const QString &, Done cb) override { cb({u"unused"_s}); }
        void stop() override {}
    } nullSrc;
    const auto corruptAtt = storeDir + u"/jobs/corrupt-row-id/"_s + freshId();
    const auto orphanAtt = storeDir + u"/jobs/"_s + freshId() + u'/' + freshId();
    require(QDir().mkpath(corruptAtt) && QDir().mkpath(orphanAtt), "mkpath corrupt and orphan backup dirs");
    writeFile(corruptAtt + u"/source.bin"_s, "precious-corrupt-backup");
    writeFile(orphanAtt + u"/source.bin"_s, "true-orphan-waste");
    {
        Queue q(storeDir, media::Tools{}, nullSrc);
        require(q.error().isEmpty() && q.corruptRecordIds().contains(u"corrupt-row-id"_s), "Queue loads with corruptId");
        require(QFileInfo::exists(corruptAtt + u"/source.bin"_s), "P0-6 corruptIds backup dir preserved");
        require(!QFileInfo::exists(orphanAtt), "true orphan dir swept cleanly");
    }

    // H2 P0-6: When SQLite DB itself fails to open/load, Queue must NEVER call sweepOrphanAttempts().
    const auto brokenDir = root + u"/queue-broken-db"_s;
    const auto protectedAtt = brokenDir + u"/jobs/"_s + freshId() + u'/' + freshId();
    require(QDir().mkpath(protectedAtt), "mkpath broken-db backup");
    writeFile(protectedAtt + u"/source.bin"_s, "precious-unopened-backup");
    writeFile(brokenDir + u"/queue.sqlite"_s, "NOT A VALID SQLITE DATABASE HEADER!!!");
    {
        Queue q(brokenDir, media::Tools{}, nullSrc);
        require(!q.error().isEmpty(), "broken DB reports error");
        require(QFileInfo::exists(protectedAtt + u"/source.bin"_s),
                "P0-6 failed DB open/load must NOT sweep jobs/* backups");
    }

    // H2 P0-5: Legacy writePhase==2 row carrying stale mtpCheckpoint loads cleanly without corrupting or deleting backup.
    const auto legacyDir = root + u"/queue-legacy-cp"_s;
    const auto legacyId = freshId(), legacyAtt = freshId();
    const auto legacyAttDir = legacyDir + u"/jobs/"_s + legacyId + u'/' + legacyAtt;
    require(QDir().mkpath(legacyAttDir), "mkpath legacy backup dir");
    writeFile(legacyAttDir + u"/source.bin"_s, "legacy-mtp-original-backup");
    {
        Store st(legacyDir);
        require(st.open(), "open legacy store");
        Job lj;
        lj.id = legacyId; lj.attempt = legacyAtt; lj.kind = MediaKind::Video;
        lj.mode = OutputMode::PhoneReplace; lj.state = State::Completed; lj.keep = true; lj.writePhase = 2;
        const MtpSnapshot snap{{"v1", "p1", "obj1", QByteArray(16, 'a'), QByteArray(16, 'p')},
                               u"clip.mp4"_s, u"2026-01-01T00:00:00Z"_s, u"{B9820000-AE6C-4804-98BA-C57B46965FE7}"_s, 26};
        lj.mtp = MtpOrigin{{{"SER", "PNP", "Phone"}, {}, Connection::Unavailable}, snap};
        lj.original = {26, QByteArray(32, '1')}; lj.backup = lj.original; lj.asset = {12, QByteArray(32, '2')};
        lj.mtpCheckpoint = MtpCheckpoint{snap, 12, MtpCheckpointKind::Installed, 0, 0, false};
        require(st.write({lj}), "write legacy row with stale mtpCheckpoint");
    }
    {
        Queue q(legacyDir, media::Tools{}, nullSrc);
        require(q.error().isEmpty() && q.corruptRecordIds().isEmpty() && q.jobs().size() == 1 &&
                !q.jobs().first().mtpCheckpoint.has_value() && QFileInfo::exists(legacyAttDir + u"/source.bin"_s),
                "P0-5 legacy writePhase!=1 stale mtpCheckpoint ignored cleanly and backup preserved");
    }

    // H2 P1-9: Transient write error (SQLITE_ABORT) must not permanently lock Store::open().
    const auto transientDir = root + u"/queue-transient"_s;
    {
        Store st(transientDir);
        require(st.open(), "open transient store");
        sqlite3 *aux = nullptr;
        const auto tDbPath = (transientDir + u"/queue.sqlite"_s).toUtf8();
        require(sqlite3_open(tDbPath.constData(), &aux) == SQLITE_OK, "open aux sqlite");
        require(sqlite3_exec(aux, "CREATE TRIGGER h2_transient BEFORE INSERT ON jobs BEGIN SELECT RAISE(ABORT, 'transient'); END;",
                             nullptr, nullptr, nullptr) == SQLITE_OK, "install transient abort trigger");
        const bool failedWrite = !st.write({sampleJob(freshId(), root + u"/ro.mp4"_s, State::Queued)});
        require(sqlite3_exec(aux, "DROP TRIGGER h2_transient;", nullptr, nullptr, nullptr) == SQLITE_OK, "drop trigger");
        sqlite3_close(aux);
        require(failedWrite && st.open() && !st.error.isEmpty(), "P1-9 transient write failure keeps Store::open() alive");
        require(st.write({sampleJob(freshId(), root + u"/rw.mp4"_s, State::Queued)}) && st.error.isEmpty(),
                "P1-9 subsequent write succeeds and clears transient error");
    }
}

void checkDesktopPaths(const QString &root) {
    // Hard gate: OneDrive / directory junction / reparse-point directories must work as export & work directories!
    const auto realTarget = root + u"/onedrive-real"_s;
    const auto junctionDir = root + u"/onedrive-link"_s;
    require(QDir().mkpath(realTarget), "create real target");
    Junction link(junctionDir, realTarget);

    require(localDirectory(junctionDir), "junction accepted by localDirectory");
    require(writableLocalDirectory(junctionDir), "junction accepted by writableLocalDirectory");
    require(validTarget(junctionDir + u"/clip.mp4"_s), "junction accepted by validTarget");

    // Store works inside a junction directory (simulating OneDrive redirected Desktop/Documents).
    {
        Store store(junctionDir + u"/queue-data"_s);
        require(store.open(), "Store opens inside junction/OneDrive directory");
        const auto j = sampleJob(freshId(), junctionDir + u"/saved.mp4"_s, State::Completed);
        require(store.write({j}) && store.load().size() == 1, "Store reads/writes inside junction directory");
    }

    // Safe Windows filename sanitization (illegal chars + reserved device names).
    require(safeName(u"CON.mp4"_s, u"v"_s, true).startsWith(u'_'), "CON reserved name prefixed");
    require(safeName(u"a:b*c?d<e>f|g.mov"_s, u"v"_s, true) == u"a_b_c_d_e_f_g.mp4"_s, "illegal chars cleaned");
    require(!validTargetName(junctionDir + u"/.phoneshrink-temp.part"_s), "internal .phoneshrink- prefix rejected as target");

    // H2 UNC long path support (\\?\UNC\server\share\...).
    const QString uncLong = u"//fileserver/share/"_s + QString(260, u'a') + u"/clip.mp4"_s;
    const QString apiUnc = runtime::fileApiPath(uncLong);
    require(apiUnc.startsWith(uR"(\\?\UNC\fileserver\share\)"_s), "UNC long path gets \\\\?\\UNC\\ prefix");

    // F2 P1: available() uses Win32 GetDiskFreeSpaceExW on long paths (>260 chars).
    {
        QString deep = root;
        for (int i = 0; i < 6; ++i) {
            deep += u"/"_s + QString(45, QChar(u'a' + i));
            const auto api = QDir::toNativeSeparators(runtime::fileApiPath(deep));
            CreateDirectoryW(reinterpret_cast<LPCWSTR>(api.utf16()), nullptr);
        }
        require(deep.size() > 260, "constructed long directory >260 chars");
        require(available(deep) > 0, "F2 available() succeeds on >260-char path via GetDiskFreeSpaceExW");
        require(available(deep + u"/nonexistent-leaf.mp4"_s) > 0, "F2 available() resolves existing parent on long path");
    }

    // F2 P1: backupRestoreName() strips trailing spaces/dots after grapheme truncation.
    {
        const QString base = u"C:/"_s + QString(200, u'd');
        const QString tricky = QString(30, u'x') + u"   ...   "_s + QString(40, u'y') + u".mp4"_s;
        const QString restored = backupRestoreName(base, tricky);
        require(!restored.isEmpty() && restored.endsWith(u".mp4"_s), "backupRestoreName preserves extension");
        const QString stem = restored.left(restored.size() - 4);
        require(!stem.endsWith(u' ') && !stem.endsWith(u'.'), "F2 backupRestoreName trims trailing spaces/dots after truncation");
    }
}

void checkAtomicPublish(const QString &root) {
    const auto realTarget = root + u"/pub-real"_s;
    const auto junctionDir = root + u"/pub-link"_s;
    require(QDir().mkpath(realTarget), "mkpath pub-real");
    Junction link(junctionDir, realTarget);

    const auto src = root + u"/asset.bin"_s;
    const QByteArray payload("PhoneShrink-B05-AtomicPublish-Payload-0123456789");
    writeFile(src, payload);
    const media::Cancel never{false};
    const auto obs = observe(src, never);
    require(obs.presence == Presence::Present && obs.stamp.valid() && obs.stamp.bytes == payload.size(),
            "observe computes valid Stamp (bytes + sha256)");

    // Publish into junction directory!
    const auto out = junctionDir + u"/output.mp4"_s;
    QString err;
    require(atomicCopyAndPublish(src, obs.stamp, out, never, err, {}, std::nullopt, true),
            "atomicCopyAndPublish succeeds through junction");
    require(readAll(out) == payload, "published bytes match");
    require(QDir(junctionDir).entryList({u".phoneshrink-*.part"_s}, QDir::Files | QDir::Hidden).isEmpty(),
            "no leftover .part file");

    // Non-overwriting publish must refuse existing target and leave it untouched!
    QString conflictErr;
    require(!atomicCopyAndPublish(src, obs.stamp, out, never, conflictErr),
            "atomicCopyAndPublish refuses overwriting existing target");
    require(readAll(out) == payload, "existing target untouched on conflict");
    require(QDir(junctionDir).entryList({u".phoneshrink-*.part"_s}, QDir::Files | QDir::Hidden).isEmpty(),
            "no leftover .part file on conflict");

    // VerifiedFile open & openTrusted both read accurately.
    auto vf = VerifiedFile::open(src, obs.stamp, never);
    auto vft = VerifiedFile::openTrusted(src, obs.stamp);
    require(vf && vft && vf->read(0, int(payload.size())) == payload && vft->read(0, int(payload.size())) == payload,
            "VerifiedFile open and openTrusted read full payload");

    // F2 P1: MoveFileExW retry on transient ERROR_SHARING_VIOLATION (antivirus / OneDrive lock) + dynamic CopyProgress step.
    {
        // Dynamic CopyProgress step on >256 KiB file in atomicCopyAndPublish:
        const auto bigSrc = root + u"/big-src.bin"_s;
        const QByteArray bigData(320 * 1024, 'B');
        writeFile(bigSrc, bigData);
        const auto bigObs = observe(bigSrc, never);
        QVector<qint64> progMarks;
        QString bigErr;
        const auto bigOut = root + u"/big-out.mp4"_s;
        require(atomicCopyAndPublish(bigSrc, bigObs.stamp, bigOut, never, bigErr,
                                     [&](qint64 done) { progMarks << done; }, std::nullopt, true),
                "F2 atomicCopyAndPublish succeeds on 320 KiB payload");
        require(progMarks.size() >= 3 && progMarks.first() < bigData.size() && progMarks.last() == bigData.size(),
                "F2 atomicCopyAndPublish emits multiple intermediate CopyProgress updates");

        // Deterministic MoveFileExW ERROR_SHARING_VIOLATION retry (locked dest AND locked source):
        const auto holdLock = [](const QString &path) -> HANDLE {
            const auto api = QDir::toNativeSeparators(runtime::fileApiPath(path));
            return CreateFileW(reinterpret_cast<LPCWSTR>(api.utf16()), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        };
        const auto moveSrc1 = root + u"/av-move-src1.bin"_s;
        const auto moveDst1 = root + u"/av-move-dst1.bin"_s;
        writeFile(moveSrc1, "moved-payload-dest-lock");
        writeFile(moveDst1, "stale-dest");
        HANDLE h1 = holdLock(moveDst1);
        require(h1 != INVALID_HANDLE_VALUE, "acquire transient sharing lock on moveWorkFile dest");
        std::thread unlocker1([h1] { Sleep(70); CloseHandle(h1); });
        const bool okDestLock = moveWorkFile(moveSrc1, moveDst1);
        unlocker1.join();
        require(okDestLock && readAll(moveDst1) == "moved-payload-dest-lock" && !QFileInfo::exists(moveSrc1),
                "F2 moveWorkFile retries MoveFileExW with MOVEFILE_REPLACE_EXISTING after dest sharing violation");

        const auto moveSrc2 = root + u"/av-move-src2.bin"_s;
        const auto moveDst2 = root + u"/av-move-dst2.bin"_s;
        writeFile(moveSrc2, "moved-payload-src-lock");
        HANDLE h2 = holdLock(moveSrc2);
        require(h2 != INVALID_HANDLE_VALUE, "acquire transient sharing lock on moveWorkFile src");
        std::thread unlocker2([h2] { Sleep(70); CloseHandle(h2); });
        const bool okSrcLock = moveWorkFile(moveSrc2, moveDst2);
        unlocker2.join();
        require(okSrcLock && readAll(moveDst2) == "moved-payload-src-lock" && !QFileInfo::exists(moveSrc2),
                "F2 moveWorkFile retries MoveFileExW after source sharing violation");
    }
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() != 3) return 2;
    try {
        const auto root = QFileInfo(args[2]).absoluteFilePath();
        require(QDir().mkpath(root), "mkpath root");
        if (args[1] == u"s02-state_machine") checkStateMachine();
        else if (args[1] == u"s02-sqlite_resilience") checkSqliteResilience(root);
        else if (args[1] == u"s02-desktop_paths") checkDesktopPaths(root);
        else if (args[1] == u"s02-atomic_publish") checkAtomicPublish(root);
        else return 2;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "s02_checks failed: %s\n", e.what());
        return 1;
    }
    return 0;
}
