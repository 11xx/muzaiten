#include "ProcessCoordinator.h"
#include "domain/binding/LocalFileBinding.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanPipeline.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#include <sqlite3.h>

#include <csignal>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <sys/resource.h>

namespace d = muzaiten::domain;
namespace binding = d::binding;
namespace md = muzaiten::musicdata;

namespace {

void require(bool ok, std::string_view message)
{
    if (!ok) throw std::runtime_error(std::string(message));
}

template<class T>
T take(d::CoreResult<T> result)
{
    if (!result) throw std::runtime_error(result.error().detail);
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

template<class T>
T await(auto start)
{
    QEventLoop loop;
    auto reply = std::make_shared<std::optional<T>>();
    start([reply, finished = QPointer(&loop)](T value) {
        reply->emplace(std::move(value));
        if (finished) finished->quit();
    });
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    if (!*reply) loop.exec();
    require(reply->has_value(), "Timed out waiting for file placement");
    return std::move(**reply);
}

enum class Fault { None, DenyCommit, LostAck, Migration };
std::atomic<Fault> fault{Fault::None};
thread_local bool touched = false;
std::atomic_int reads{0}, writes{0}, receipts{0}, sourceWrites{0}, narrowSteps{0};

int instrument(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    const auto *filename = sqlite3_db_filename(db, "main");
    if (!filename || !std::string_view(filename).ends_with("/core.sqlite")) return SQLITE_OK;
    if (sqlite3_db_readonly(db, "main") == 0) {
        const auto status = sqlite3_set_authorizer(db, [](void *, int action, const char *first, const char *,
            const char *, const char *) {
            if (action == SQLITE_TRANSACTION && std::string_view(first) == "COMMIT" && touched
                && (fault == Fault::DenyCommit || fault == Fault::Migration)) return SQLITE_DENY;
            return SQLITE_OK;
        }, nullptr);
        if (status != SQLITE_OK) return status;
    }
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE,
        [](unsigned event, void *, void *raw, void *) {
            auto *stmt = static_cast<sqlite3_stmt *>(raw);
            const char *text = sqlite3_sql(stmt);
            const std::string_view sql(text ? text : "");
            if (event == SQLITE_TRACE_PROFILE) {
                if (sql == "COMMIT" && touched && fault == Fault::LostAck) {
                    std::cout << "committed before acknowledgement" << std::endl;
                    std::raise(SIGKILL);
                }
                if (sql.starts_with("SELECT p.relative_path"))
                    narrowSteps += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
                return 0;
            }
            if (sql.starts_with("BEGIN")) touched = false;
            if (sql.starts_with("SELECT p.relative_path")) ++reads;
            if (sql.starts_with("INSERT INTO ops_file_placement") || sql.starts_with("UPDATE ops_file_placement")) {
                ++writes;
                touched = true;
            }
            if (sql.starts_with("CREATE INDEX ops_file_pending") || sql.starts_with("CREATE TABLE ops_file_capture")) touched = true;
            if (sql.starts_with("INSERT INTO ops_command")) ++receipts;
            if (sql.starts_with("INSERT INTO ops_source_group") || sql.starts_with("DELETE FROM ops_source_group"))
                ++sourceWrites;
            return 0;
        }, nullptr);
}

d::CoreCommandOutcome submit(d::DomainCoordinator &owner, d::CoreCommand command)
{
    return take(await<d::CoreResult<d::CoreCommandOutcome>>([&](auto reply) {
        take(owner.submit({}, std::move(command), std::move(reply)));
    }));
}

QJsonArray handle(const d::FilePlacementHandle &value)
{
    return {QString::fromStdString(value.file), qint64(value.version)};
}

QJsonArray signature(const ScanFileSignature &value)
{
    return {qint64(value.size), qint64(value.mtimeSeconds),
        value.mtimeNanoseconds ? QJsonValue(*value.mtimeNanoseconds) : QJsonValue(QJsonValue::Null)};
}

void print(const QJsonValue &value)
{
    const auto json = value.isArray() ? QJsonDocument(value.toArray()) : QJsonDocument(value.toObject());
    std::cout << json.toJson(QJsonDocument::Compact).constData() << '\n';
}

void printOutcome(const d::CoreCommandOutcome &outcome)
{
    QJsonArray files;
    for (const auto &file : outcome.filePlacements) files.append(handle(file));
    QJsonObject body{{"frontier", qint64(*outcome.acceptedFrontier)}, {"changed", outcome.changed},
        {"replayed", outcome.replayed}, {"files", files}};
    if (outcome.fileScan) body.insert("scan", QJsonArray{qint64(outcome.fileScan->root), qint64(outcome.fileScan->epoch)});
    print(body);
}

ScanFileChanges input()
{
    QFile in;
    require(in.open(stdin, QIODevice::ReadOnly), "Cannot open change input");
    ScanFileChanges changes;
    for (const auto &item : QJsonDocument::fromJson(in.readAll()).array()) {
        const auto row = item.toArray();
        const auto witness = row.at(2).toArray();
        ScanFileChange file{QFile::encodeName(row.at(0).toString()).toStdString(), {}, {}};
        if (!row.at(1).isNull()) file.expectedVersion = row.at(1).toInteger();
        if (!witness.isEmpty()) {
            file.signature = ScanFileSignature{witness.at(0).toInteger(), witness.at(1).toInteger(), {}};
            if (!witness.at(2).isNull()) file.signature->mtimeNanoseconds = witness.at(2).toInt();
        }
        changes.push_back(std::move(file));
    }
    return changes;
}

ScanPipeline::PlacementMap loadPlacements(const d::CorePath &core, const std::string &root, d::FileScanToken token)
{
    const auto snapshot = take(d::CoreStore::open(core));
    require(take(snapshot.fileRoot(root)) == token, "Scan opened an obsolete root snapshot");
    ScanPipeline::PlacementMap result;
    std::string after;
    for (;;) {
        auto page = take(snapshot.filePlacements(token.root, after, d::maxFilePlacementPage));
        if (page.empty()) break;
        after = page.back().relativePath;
        for (auto &file : page)
            result.emplace(std::move(file.relativePath),
                ScanFileState{file.signature, file.handle.version, file.present, file.retry, file.captured, file.pending});
        if (page.size() < d::maxFilePlacementPage) break;
    }
    return result;
}

struct ScanResult {
    std::optional<binding::PlacementWalk> walk;
    std::uint64_t frontier;
    qint64 found = 0;
    bool incomplete = false, canceled = false;
};

ScanResult scan(d::DomainCoordinator &owner, const d::CorePath &core, const std::string &root,
    const std::string &id, bool cancel, bool quiet = false)
{
    auto sourceSnapshot = owner.sourceIndex();
    QElapsedTimer timer;
    timer.start();
    const auto opened = submit(owner, {id, d::BeginFileScan{root}, {}});
    const auto token = *opened.fileScan;
    ScanResult scanResult{{}, *opened.acceptedFrontier};
    auto delivery = std::make_shared<ScanDelivery>();
    ScanPipeline::Options options;
    options.walkerThreads = 2;
    options.lowPriority = false;
    options.delivery = delivery;
    if (quiet) options.observePlacements = ScanPipeline::Options::ObservePlacements{token,
        [&](auto walk) { scanResult.walk.emplace(std::move(walk)); }};
    options.loadFilePlacements = [&]() -> std::expected<ScanPipeline::PlacementMap, QString> {
        try {
            return loadPlacements(core, root, token);
        } catch (const std::exception &error) {
            return std::unexpected(QString::fromUtf8(error.what()));
        }
    };

    ScanPipeline pipeline(QFile::decodeName(root.c_str()), 0, {}, options);
    QEventLoop loop;
    QObject context;
    bool incomplete = false, finished = false, canceled = false, tags = false, validDelivery = true;
    qint64 found = 0, skipped = 0;
    unsigned chunks = 0, positives = 0, missing = 0;
    std::string error;
    pipeline.filePlacementsReady.connect([&](ScanFileChanges files) {
        QMetaObject::invokeMethod(&context, [&, files = std::move(files)]() mutable {
            const auto deliveryState = delivery->state();
            validDelivery &= deliveryState.inFlight && deliveryState.emitted == int(chunks + 1)
                && deliveryState.released == int(chunks) && !files.empty() && files.size() <= maxScanFileChanges;
            ++chunks;
            for (const auto &file : files) file.signature ? ++positives : ++missing;
            auto request = owner.submit(owner.aliveToken(), {id + "-batch-" + std::to_string(chunks),
                d::UpdateFilePlacements{token, std::move(files)}, {}}, [&](auto result) {
                if (!result) {
                    error = result.error().detail;
                    delivery->close(true);
                    return;
                }
                validDelivery &= !result->replayed && result->acceptedFrontier.has_value();
                if (result->acceptedFrontier) scanResult.frontier = *result->acceptedFrontier;
                if (cancel) pipeline.cancel();
                delivery->release();
            });
            if (!request) {
                error = request.error().detail;
                delivery->close(true);
            }
        }, Qt::QueuedConnection);
    });
    pipeline.batchReady.connect([&](const QVector<::Track> &) {
        QMetaObject::invokeMethod(&context, [&] { tags = true; }, Qt::QueuedConnection);
    });
    pipeline.enumeratedReady.connect([&](const QVector<::Track> &) {
        QMetaObject::invokeMethod(&context, [&] { tags = true; }, Qt::QueuedConnection);
    });
    pipeline.fingerprintsUnavailable.connect([&](const QString &reason) {
        QMetaObject::invokeMethod(&context, [&, reason] { error = reason.toStdString(); }, Qt::QueuedConnection);
    });
    pipeline.enumerationIncomplete.connect([&](const QString &, bool) {
        QMetaObject::invokeMethod(&context, [&] { incomplete = true; }, Qt::QueuedConnection);
    });
    pipeline.finished.connect([&](qint64 enumerated, qint64 indexed, qint64 unchanged, bool stopped) {
        QMetaObject::invokeMethod(&context, [&, enumerated, indexed, unchanged, stopped] {
            found = enumerated;
            skipped = unchanged;
            canceled = stopped;
            tags |= indexed != 0;
            finished = true;
            loop.quit();
        }, Qt::QueuedConnection);
    });
    QTimer::singleShot(20000, &loop, [&] {
        pipeline.cancel();
        loop.quit();
    });
    std::thread producer([&] { pipeline.run(); });
    loop.exec();
    producer.join();
    require(error.empty(), error);
    require(finished && validDelivery && !tags, "Placement enumeration crossed the delivery or tag boundary");
    require(!delivery->state().inFlight && delivery->state().emitted == delivery->state().released,
        "Finished overtook a placement receipt");
    require(owner.sourceIndex() == sourceSnapshot, "Private scan republished accepted catalogue sources");
    scanResult.found = found;
    scanResult.incomplete = incomplete;
    scanResult.canceled = canceled;
    if (quiet) return scanResult;
    struct rusage usage {};
    getrusage(RUSAGE_SELF, &usage);
    print(QJsonObject{{"peakRssKiB", qint64(usage.ru_maxrss)}, {"root", qint64(token.root)}, {"epoch", qint64(token.epoch)}, {"found", found}, {"skipped", skipped},
        {"incomplete", incomplete}, {"canceled", canceled}, {"chunks", qint64(chunks)},
        {"positives", qint64(positives)}, {"missing", qint64(missing)}, {"reads", reads.load()},
        {"writes", writes.load()}, {"receipts", receipts.load()}, {"sourceWrites", sourceWrites.load()},
        {"us", timer.nsecsElapsed() / 1000}});
    return scanResult;
}

QJsonArray row(const d::FilePlacement &file)
{
    return {QFile::decodeName(file.relativePath.c_str()), handle(file.handle), signature(file.signature),
        file.present, file.pending};
}

const char *statusName(binding::LocalBindingStatus status)
{
    using enum binding::LocalBindingStatus;
    switch (status) {
    case Qualified: return "qualified";
    case Disabled: return "disabled";
    case Incomplete: return "incomplete";
    case Stale: return "stale";
    case Cancelled: return "cancelled";
    case ChangeLimit: return "change-limit";
    case ReadLimit: return "read-limit";
    case SourceUnverified: return "source-unverified";
    case SourceStillPresent: return "source-still-present";
    case NoCandidate: return "no-candidate";
    case InsufficientContent: return "insufficient-content";
    case ConflictingEvidence: return "conflicting-evidence";
    case Ambiguous: return "ambiguous";
    case AlreadyBound: return "already-bound";
    case RestoreProvenanceUnknown: return "restore-provenance-unknown";
    }
    throw std::runtime_error("Unknown local binding status");
}

QJsonObject preview(const binding::LocalBindingPreview &plan)
{
    QJsonArray candidates, heads, fields;
    for (const auto &candidate : plan.candidates) {
        candidates.append(QJsonObject{{"root", QString::fromStdString(candidate.root)},
            {"epoch", qint64(candidate.scan.epoch)}, {"placement", row(candidate.placement)}});
    }
    for (const auto &head : plan.sourceHeads) heads.append(QString::fromStdString(head));
    for (auto field : plan.corroboratedFields)
        fields.append(QString::fromUtf8(field.data(), static_cast<qsizetype>(field.size())));
    QJsonObject value{{"status", statusName(plan.status)}, {"rule", QString::fromUtf8(plan.rule.data(), static_cast<qsizetype>(plan.rule.size()))},
        {"from", QString::fromStdString(plan.formerFile)}, {"frontier", qint64(plan.frontier)},
        {"candidates", candidates}, {"heads", heads}, {"fields", fields}, {"bytes", qint64(plan.bytesRead)}};
    if (plan.target) {
        value.insert("target", QString::fromStdString(plan.target->subject));
        value.insert("recording", QString::fromStdString(plan.target->recording));
        if (plan.target->edition) value.insert("edition", QString::fromStdString(*plan.target->edition));
    }
    if (plan.addition) value.insert("add", QString::fromStdString(plan.addition->from));
    if (plan.witness) {
        const char *basisName = "wave-stereo-pcm16le-sha256/1";
        if (plan.witness->basis == binding::ContentBasis::WholeFileSha256) basisName = "whole-file-sha256/1";
        else if (plan.witness->basis == binding::ContentBasis::FlacStreamInfoMd5) basisName = "flac-streaminfo-md5/1";
        value.insert("basis", basisName);
        value.insert("sha256", QString::fromStdString(plan.witness->sha256));
        value.insert("rate", int(plan.witness->sampleRate));
        value.insert("frames", qint64(plan.witness->frames));
    }
    return value;
}

std::string mint(std::string_view prefix)
{
    return md::TypeId::mint(prefix).format();
}

void append(d::AdmitCatalogue &batch, md::RecordKind kind, QJsonObject fields)
{
    const std::string twin = QJsonDocument(std::move(fields)).toJson(QJsonDocument::Compact).toStdString() + '\n';
    batch.records.push_back({kind, md::buildTwinRecord(twin)});
}

QString localUri(const std::string &filename)
{
    return QUrl::fromLocalFile(QFile::decodeName(filename.c_str())).toString(QUrl::FullyEncoded);
}

std::string admitBinding(d::DomainCoordinator &owner, const d::CorePath &core, const d::FilePlacement &file,
    const std::string &filename, const std::string &target, const std::string &recording, bool bind,
    const std::string &edition = {})
{
    const auto verified = take(d::CoreStore::open(core));
    const auto origin = QString::fromStdString(take(verified.installation()).writerOrigin);
    d::AdmitCatalogue batch;
    const auto q = [](const std::string &text) { return QString::fromStdString(text); };
    if (!take(verified.find(recording)))
        append(batch, md::RecordKind::Recording, {{"id", q(recording)}, {"title", "Fixture"}, {"duration_ms", 1000}});
    if (!edition.empty()) {
        append(batch, md::RecordKind::Release, {{"id", q(edition)}, {"title", "Fixture Edition"},
            {"media", QJsonArray{QJsonObject{{"position", 1},
                {"tracks", QJsonArray{QJsonObject{{"id", q(target)}, {"position", 1}, {"title", "Fixture"}}}}}}}});
        append(batch, md::RecordKind::Link, {{"id", q(mint("link"))}, {"from", q(target)},
            {"relation", "plays-recording"}, {"to", q(recording)}, {"state", "accepted"}, {"origin", origin}, {"at", 0}, {"supersedes", QJsonArray{}}});
    }
    if (!take(verified.find(file.handle.file)))
        append(batch, md::RecordKind::File, {{"id", q(file.handle.file)}, {"locator", localUri(filename)},
            {"size", qint64(file.signature.size)}, {"mtime", qint64(file.signature.mtimeSeconds)}});
    const auto revision = mint("link");
    if (bind)
        append(batch, md::RecordKind::Link, {{"id", q(revision)}, {"from", q(file.handle.file)},
            {"relation", "file-of"}, {"to", q(target)}, {"state", "accepted"}, {"origin", origin}, {"at", 0}, {"supersedes", QJsonArray{}}});
    submit(owner, {"admit-" + revision, std::move(batch), {}});
    return revision;
}

binding::LocalBindingCut seal(const d::CorePath &core, const ScanResult &a, const ScanResult *b = nullptr)
{
    auto snapshot = take(d::CoreStore::open(core));
    std::vector<binding::PlacementWalk> walks;
    if (a.walk) walks.push_back(*a.walk);
    if (b && b->walk) walks.push_back(*b->walk);
    return take(binding::LocalBindingCut::seal(snapshot, b ? b->frontier : a.frontier, std::move(walks)));
}

void bindingScenario(d::DomainCoordinator &owner, const d::HistoryPath &historyPath, const d::CorePath &core,
    const std::filesystem::path &area, std::string_view scenario)
{
    namespace fs = std::filesystem;
    const auto origin = (area / "root").native();
    const auto targetRoot = scenario == "cross-root" || scenario == "unavailable" || scenario == "replacement" || scenario == "empty"
        ? (area / "other").native() : origin;
    const auto oldPath = fs::path(origin) / "old.wav";
    const auto newPath = fs::path(targetRoot) / "new.wav";
    if (scenario == "wide") {
        fs::create_directory(area / "offline");
        for (unsigned rootIndex = 0; rootIndex < 12; ++rootIndex) {
            const auto outside = area / ("outside-" + std::to_string(rootIndex));
            fs::create_directory(outside);
            for (unsigned trackIndex = 0; trackIndex < 96; ++trackIndex)
                fs::create_hard_link(oldPath, outside / (std::to_string(trackIndex) + ".wav"));
            scan(owner, core, outside.native(), outside.filename().native(), false, true);
            fs::rename(outside, area / "offline" / outside.filename());
        }
    }
    const auto start = scan(owner, core, origin, "initial", false, true);
    require(start.walk.has_value(), "Initial placement scan did not finish");
    const auto initial = take(d::CoreStore::open(core));
    const auto original = *take(initial.filePlacement(start.walk->scan().root, "old.wav"));
    const auto kept = *take(initial.filePlacement(start.walk->scan().root, "keep.wav"));
    const auto recording = mint("recording");
    const auto unrelated = mint("recording");
    const auto edition = mint("release");
    const auto track = mint("track");
    const binding::LocalBindingTarget target{recording, track, edition};
    const auto originalHead = admitBinding(owner, core, original, oldPath.native(), track, recording, true, edition);
    const auto otherHead = admitBinding(owner, core, kept, (fs::path(origin) / "keep.wav").native(),
        unrelated, unrelated, true);

    const auto listened = mint("listen");
    take(await<d::CoreResult<d::NativeListenOutcome>>([&](auto reply) {
        const auto source = QJsonDocument(QJsonObject{{"file", QString::fromStdString(original.handle.file)}});
        take(owner.submit({}, d::ListenCommand{listened, recording,
            md::buildTwinRecord("{\"utc\":1234,\"precision\":\"millisecond\",\"anchor\":\"start\"}\n"),
            md::buildTwinRecord(source.toJson(QJsonDocument::Compact).toStdString() + '\n'), {}}, std::move(reply)));
    }));
    const auto beforeHistory = take(d::HistoryStore::open(historyPath));
    const auto listen = take(beforeHistory.find(listened));
    require(listen.has_value(), "Listen was not held");
    const auto listening = md::decodeRecord(listen->body);
    const auto *listeningSource = md::member(listening, "source");
    require(listeningSource && md::textMember(*listeningSource, "file") == original.handle.file,
        "Listen lost its original file");
    const auto heldScan = scan(owner, core, origin, "held", false, true);
    const auto heldCut = seal(core, heldScan);
    const auto held = take(binding::LocalBindingReader::hold(take(d::CoreStore::open(core)),
        heldCut, origin, "old.wav", target));
    const d::LinkKey former{original.handle.file, "file-of", d::EntityTarget{track}};
    const auto restore = take(binding::LocalBindingReader::restore(core, heldCut, former, target, &held, {true, 1}));

    if (scenario.starts_with("restore-")) {
        std::optional<ScanResult> second;
        if (scenario == "restore-changed" || scenario == "restore-wrong-edition")
            fs::rename(area / "staged.wav", oldPath);
        else if (scenario == "restore-absent")
            fs::rename(oldPath, area / "away.wav");
        else if (scenario == "restore-relinked")
            admitBinding(owner, core, original, oldPath.native(), unrelated, unrelated, true);
        else if (scenario == "restore-cross-root") {
            fs::rename(origin, area / "detached");
            fs::copy_file(area / "detached" / "old.wav", area / "other" / "old.wav");
        }
        auto refresh = scan(owner, core, origin, "after-restore-change", false, true);
        if (scenario == "restore-ambiguous")
            second.emplace(scan(owner, core, area.native(), "overlapping-root", false, true));
        else if (scenario == "restore-cross-root")
            second.emplace(scan(owner, core, (area / "other").native(), "other-root", false, true));
        const auto selected = seal(core, refresh, second ? &*second : nullptr);
        const auto after = take(binding::LocalBindingReader::restore(core, selected, former, target, &held, {true, 1}));
        const auto snapshot = take(d::CoreStore::open(core));
        const auto retained = take(snapshot.linkHeads({kept.handle.file, "file-of", d::EntityTarget{unrelated}}));
        require(retained.state == d::LinkState::Accepted && retained.heads.ids == std::vector{otherHead},
            "Restore preview changed an independent acceptance");
        print(QJsonObject{{"restore", preview(restore)}, {"after", preview(after)}});
        return;
    }

    if (scenario == "unchanged") {
        require(heldScan.walk && heldScan.walk->changes().empty(), "Unchanged pass emitted placement changes");
        print(QJsonObject{{"move", preview(take(binding::LocalBindingReader::move(core, heldCut, held, {true, 1})))},
            {"restore", preview(restore)}, {"walkChanges", qint64(heldScan.walk->changes().size())}});
        return;
    }

    fs::rename(oldPath, newPath);
    if (scenario == "retag" || scenario == "fields" || scenario == "stereo" || scenario == "read-limit"
        || scenario == "insufficient")
        fs::rename(area / "staged.wav", newPath);
    if (scenario == "ambiguous") fs::copy_file(newPath, fs::path(targetRoot) / "also.wav");
    if (scenario == "change-overflow") {
        for (unsigned i = 0; i < 64; ++i)
            fs::create_hard_link(newPath, fs::path(targetRoot) / ("copy-" + std::to_string(i) + ".wav"));
    }
    if (scenario == "empty") fs::rename(fs::path(origin) / "keep.wav", area / "away.wav");
    if (scenario == "partial") fs::permissions(fs::path(origin) / "locked", fs::perms::none);
    if (scenario == "unavailable" || scenario == "replacement") fs::rename(origin, area / "detached");
    if (scenario == "replacement") {
        fs::create_directory(origin);
        fs::copy_file(area / "detached" / "keep.wav", fs::path(origin) / "keep.wav");
    }
    auto fromRun = scan(owner, core, origin, "former", scenario == "cancel", true);
    if (scenario == "partial") fs::permissions(fs::path(origin) / "locked", fs::perms::owner_all);
    std::optional<ScanResult> toRun;
    if (targetRoot != origin) toRun.emplace(scan(owner, core, targetRoot, "destination", false, true));
    const auto cut = seal(core, fromRun, toRun ? &*toRun : nullptr);
    QElapsedTimer time;
    time.start();
    const auto previousReads = reads.load();
    const auto previousSteps = narrowSteps.load();
    const auto plan = take(binding::LocalBindingReader::move(core, cut, held, {true, 1}));
    const auto elapsed = time.nsecsElapsed() / 1000;
    const auto placementReads = reads.load() - previousReads;
    const auto placementSteps = narrowSteps.load() - previousSteps;
    const auto disabled = take(binding::LocalBindingReader::move(core, cut, held, {false, 1}));
    const auto changeLimit = take(binding::LocalBindingReader::move(core, cut, held, {true, 0}));
    unsigned checkpoints = 0;
    const auto cancelled = take(binding::LocalBindingReader::move(core, cut, held, {true, 1},
        [&] { return ++checkpoints == 4; }));
    const QJsonObject walkOutcome{{"complete", fromRun.walk.has_value()}, {"incomplete", fromRun.incomplete},
        {"canceled", fromRun.canceled}, {"found", fromRun.found}};
    QJsonObject more;
    if (scenario == "unavailable") {
        fs::rename(area / "detached", origin);
        fromRun = scan(owner, core, origin, "recovered", false, true);
        const auto recovered = seal(core, *toRun, &fromRun);
        more.insert("recovered", preview(take(binding::LocalBindingReader::move(core, recovered, held, {true, 1}))));
    }
    if (scenario == "rename") {
        fs::copy_file(newPath, oldPath);
        more.insert("reappeared", preview(take(binding::LocalBindingReader::move(core, cut, held, {true, 1}))));
        fs::remove(oldPath);
        auto latest = take(d::CoreStore::open(core));
        const auto stamp = take(latest.committedWriteStamp());
        scan(owner, core, origin, "advanced-unchanged", false, true);
        more.insert("staleEpoch", preview(take(binding::LocalBindingReader::move(core, cut, held, {true, 1}))));
        const auto mtime = fs::last_write_time(newPath);
        fs::last_write_time(newPath, mtime + std::chrono::nanoseconds(1));
        scan(owner, core, origin, "advanced", false, true);
        fs::last_write_time(newPath, mtime);
        auto advanced = take(d::CoreStore::open(core));
        require(take(advanced.installation()).frontier == cut.frontier()
            && take(advanced.committedWriteStamp()) != stamp, "Stale control did not advance the private write cut");
        more.insert("stale", preview(take(binding::LocalBindingReader::move(core, cut, held, {true, 1}))));
        more.insert("staleRestore", preview(take(binding::LocalBindingReader::restore(core, cut, former,
            target, &held, {true, 1}))));
    }
    if (scenario == "relinked") {
        auto current = take(d::CoreStore::open(core));
        const auto copy = *take(current.filePlacement(fromRun.walk->scan().root, "new.wav"));
        admitBinding(owner, core, copy, newPath.native(), unrelated, unrelated, true);
        const auto selected = take(d::CoreStore::open(core));
        const auto refreshed = take(binding::LocalBindingCut::seal(selected,
            take(selected.installation()).frontier, {*fromRun.walk}));
        more.insert("relinked", preview(take(binding::LocalBindingReader::move(core, refreshed, held, {true, 1}))));
    }
    const auto after = take(d::CoreStore::open(core));
    const auto old = take(after.filePlacement(start.walk->scan().root, "old.wav"));
    require(old && old->handle.file == original.handle.file, "Former assigned file ID changed");
    const auto heads = take(after.linkHeads(former));
    require(heads.state == d::LinkState::Accepted && heads.heads.ids == std::vector{originalHead},
        "Former acceptance changed during preview");
    const auto independent = take(after.linkHeads({kept.handle.file, "file-of", d::EntityTarget{unrelated}}));
    require(independent.state == d::LinkState::Accepted && independent.heads.ids == std::vector{otherHead},
        "Unrelated acceptance changed during preview");
    const auto afterHistory = take(d::HistoryStore::open(historyPath));
    require(take(afterHistory.find(listened))->body == listen->body, "Listen history changed during preview");
    struct rusage usage {};
    getrusage(RUSAGE_SELF, &usage);
    print(QJsonObject{{"move", preview(plan)}, {"restore", preview(restore)}, {"extra", more},
        {"disabled", preview(disabled)}, {"limit", preview(changeLimit)}, {"cancelled", preview(cancelled)},
        {"walk", walkOutcome}, {"old", row(*old)}, {"oldBefore", row(original)},
        {"placementReads", placementReads}, {"placementSteps", placementSteps}, {"microseconds", elapsed},
        {"peakRssKiB", qint64(usage.ru_maxrss)}});
}

void restoredScenario(d::DomainCoordinator &owner, const d::CorePath &core, const std::string &root,
    const std::string &file, const std::string &recording)
{
    const auto scanResult = scan(owner, core, root, "restored-walk", false, true);
    const auto cut = seal(core, scanResult);
    const auto old = take(d::CoreStore::open(core));
    const auto stamp = take(old.committedWriteStamp());
    const auto previous = take(old.find(file));
    const binding::LocalBindingTarget target{recording, recording, {}};
    const d::LinkKey former{file, "file-of", d::EntityTarget{recording}};
    require(take(old.linkHeads(former)).state != d::LinkState::Accepted, "B0 acquired installation trust");
    const auto plan = take(binding::LocalBindingReader::restore(core, cut, former, target, nullptr, {true, 1}));
    const auto after = take(d::CoreStore::open(core));
    require(take(after.committedWriteStamp()) == stamp && take(after.find(file))->body == previous->body,
        "Preview modified restored store");
    print(preview(plan));
}

void bindingBudgetScenario(d::DomainCoordinator &owner, const d::CorePath &core, const std::filesystem::path &area,
    int argc, char **argv)
{
    namespace fs = std::filesystem;
    QJsonObject results;
    for (int i = 5; i < argc; ++i) {
        const std::string name(argv[i]);
        const auto caseArea = area / name;
        const auto root = caseArea / "root";
        const auto staged = caseArea / "staged";
        std::vector<fs::path> originals;
        for (const auto &entry : fs::directory_iterator(root)) {
            if (entry.is_regular_file()) originals.push_back(entry.path());
        }
        require(originals.size() == 1, "Expected exactly one source file in root");
        const auto oldPath = originals.front();
        const auto oldRel = oldPath.filename().native();

        const auto start = scan(owner, core, root.native(), name + "-initial", false, true);
        require(start.walk.has_value(), "Initial placement scan did not finish");
        const auto initial = take(d::CoreStore::open(core));
        const auto original = *take(initial.filePlacement(start.walk->scan().root, oldRel));
        const auto recording = mint("recording");
        const auto edition = mint("release");
        const auto track = mint("track");
        const binding::LocalBindingTarget target{recording, track, edition};
        admitBinding(owner, core, original, oldPath.native(), track, recording, true, edition);

        const auto heldScan = scan(owner, core, root.native(), name + "-held", false, true);
        const auto heldCut = seal(core, heldScan);
        const auto held = take(binding::LocalBindingReader::hold(take(d::CoreStore::open(core)),
            heldCut, root.native(), oldRel, target));

        fs::remove(oldPath);
        std::vector<fs::path> candidates;
        for (const auto &entry : fs::directory_iterator(staged)) {
            if (entry.is_regular_file()) candidates.push_back(entry.path());
        }
        std::ranges::sort(candidates);
        for (const auto &candidate : candidates)
            fs::rename(candidate, root / candidate.filename());

        const auto movedScan = scan(owner, core, root.native(), name + "-moved", false, true);
        const auto cut = seal(core, movedScan);
        const auto plan = take(binding::LocalBindingReader::move(core, cut, held, {true, 1}));
        results.insert(QString::fromStdString(name), preview(plan));
    }
    print(results);
}

int run(int argc, char **argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "sqlite-version") {
        std::cout << sqlite3_libversion() << '\n';
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "mint") {
        std::cout << d::GenerationId::mint().text() << '\n';
        return 0;
    }
    require(argc >= 4, "Expected profile, generation and operation");
    qputenv("MUZAITEN_STATE_ROOT", argv[1]);
    const auto generation = take(d::GenerationId::parse(argv[2]));
    const auto profile = AppPaths::resolveProfile();
    const auto path = take(d::HistoryPath::checked(profile, generation));
    const auto core = take(d::CorePath::checked(profile, generation));
    const std::string_view operation(argv[3]);
    if (qEnvironmentVariableIsSet("MZT_TEST_DENY_PLACEMENT_MIGRATION")) fault = Fault::Migration;
    require(sqlite3_auto_extension(reinterpret_cast<void (*)()>(instrument)) == SQLITE_OK, "Install SQLite probe");
    if (operation == "snapshot" || operation == "pending" || operation == "find") {
        require(argc >= 5, "Expected absolute scan root");
        const auto snapshot = take(d::CoreStore::open(core));
        const auto token = take(snapshot.fileRoot(argv[4]));
        require(token.has_value(), "Scan root is unregistered");
        QJsonArray result;
        if (operation == "find") {
            require(argc == 6, "Expected relative file path");
            if (const auto file = take(snapshot.filePlacement(token->root, argv[5]))) result.append(row(*file));
        } else {
            const auto filter = operation == "pending" ? d::FilePlacementFilter::Pending : d::FilePlacementFilter::All;
            const auto limit = argc > 6 ? std::stoul(argv[6]) : d::maxFilePlacementPage;
            require(limit <= std::numeric_limits<unsigned>::max(), "Page limit exceeds the argument range");
            const auto files = take(snapshot.filePlacements(token->root,
                argc > 5 ? argv[5] : "", static_cast<unsigned>(limit), filter));
            for (const auto &file : files) result.append(row(file));
        }
        print(QJsonObject{{"scan", QJsonArray{qint64(token->root), qint64(token->epoch)}}, {"rows", result},
            {"steps", narrowSteps.load()}, {"reads", reads.load()}});
        return 0;
    }

    muzaiten::test::ProcessCoordinator owner;
    take(await<d::CoreResult<void>>([&](auto reply) {
        owner = muzaiten::test::makeProcessCoordinator(path,
            operation == "init" || operation == "binding-scenario" || operation == "binding-budget"
                ? d::DomainOpen::InitializePair : d::DomainOpen::ExistingPair, std::move(reply));
    }));
    if (operation == "open" || operation == "init") return 0;
    if (operation == "binding-scenario" && argc == 6) {
        bindingScenario(*owner, path, core, argv[4], argv[5]);
        return 0;
    }
    if (operation == "binding-budget" && argc >= 6) {
        bindingBudgetScenario(*owner, core, argv[4], argc, argv);
        return 0;
    }
    if (operation == "binding-restore" && argc == 7) {
        restoredScenario(*owner, core, argv[4], argv[5], argv[6]);
        return 0;
    }
    require(argc >= 6, "Expected a root and command identity");
    if (operation == "scan" || operation == "cancel-scan") {
        scan(*owner, core, argv[4], argv[5], operation == "cancel-scan");
    } else if (operation == "begin") {
        printOutcome(submit(*owner, {argv[5], d::BeginFileScan{argv[4]}, {}}));
    } else {
        require(argc == 7 || argc == 8, "Expected root, command identity and epoch");
        if (operation == "deny") fault = Fault::DenyCommit;
        if (operation == "lost") fault = Fault::LostAck;
        require(operation == "deny" || operation == "lost" || operation == "update", "Unknown placement command");
        printOutcome(submit(*owner, {argv[5], d::UpdateFilePlacements{{std::stoll(argv[4]), std::stoll(argv[6]), argc == 8 ? argv[7] : generation.text()},
            input()}, {}}));
    }
    return 0;
}

}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    try {
        return run(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
