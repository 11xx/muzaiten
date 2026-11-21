#include "ProcessCoordinator.h"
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
#include <sqlite3.h>

#include <csignal>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <sys/resource.h>

namespace d = muzaiten::domain;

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
        take(owner.submit(nullptr, std::move(command), std::move(reply)));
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
                ScanFileState{file.signature, file.handle.version, file.present});
        if (page.size() < d::maxFilePlacementPage) break;
    }
    return result;
}

void scan(d::DomainCoordinator &owner, const d::CorePath &core, const std::string &root,
    const std::string &id, bool cancel)
{
    auto sourceSnapshot = owner.sourceIndex();
    QElapsedTimer timer;
    timer.start();
    const auto token = *submit(owner, {id, d::BeginFileScan{root}, {}}).fileScan;
    auto delivery = std::make_shared<ScanDelivery>();
    ScanPipeline::Options options;
    options.walkerThreads = 2;
    options.lowPriority = false;
    options.delivery = delivery;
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
    QObject::connect(&pipeline, &ScanPipeline::filePlacementsReady, &context, [&](ScanFileChanges files) {
        const auto deliveryState = delivery->state();
        validDelivery &= deliveryState.inFlight && deliveryState.emitted == int(chunks + 1)
            && deliveryState.released == int(chunks) && !files.empty() && files.size() <= maxScanFileChanges;
        ++chunks;
        for (const auto &file : files) file.signature ? ++positives : ++missing;
        auto request = owner.submit(&context, {id + "-batch-" + std::to_string(chunks),
            d::UpdateFilePlacements{token, std::move(files)}, {}}, [&](auto result) {
            if (!result) {
                error = result.error().detail;
                delivery->close(true);
                return;
            }
            validDelivery &= !result->replayed;
            if (cancel) pipeline.cancel();
            delivery->release();
        });
        if (!request) {
            error = request.error().detail;
            delivery->close(true);
        }
    }, Qt::QueuedConnection);
    QObject::connect(&pipeline, &ScanPipeline::batchReady, &context, [&] { tags = true; }, Qt::QueuedConnection);
    QObject::connect(&pipeline, &ScanPipeline::enumeratedReady, &context, [&] { tags = true; }, Qt::QueuedConnection);
    QObject::connect(&pipeline, &ScanPipeline::fingerprintsUnavailable, &context,
        [&](const QString &reason) { error = reason.toStdString(); }, Qt::QueuedConnection);
    QObject::connect(&pipeline, &ScanPipeline::enumerationIncomplete, &context,
        [&] { incomplete = true; }, Qt::QueuedConnection);
    QObject::connect(&pipeline, &ScanPipeline::finished, &context, [&](qint64 enumerated, qint64 indexed,
        qint64 unchanged, bool stopped) {
        found = enumerated;
        skipped = unchanged;
        canceled = stopped;
        tags |= indexed != 0;
        finished = true;
        loop.quit();
    }, Qt::QueuedConnection);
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
    struct rusage usage {};
    getrusage(RUSAGE_SELF, &usage);
    print(QJsonObject{{"peakRssKiB", qint64(usage.ru_maxrss)}, {"root", qint64(token.root)}, {"epoch", qint64(token.epoch)}, {"found", found}, {"skipped", skipped},
        {"incomplete", incomplete}, {"canceled", canceled}, {"chunks", qint64(chunks)},
        {"positives", qint64(positives)}, {"missing", qint64(missing)}, {"reads", reads.load()},
        {"writes", writes.load()}, {"receipts", receipts.load()}, {"sourceWrites", sourceWrites.load()},
        {"us", timer.nsecsElapsed() / 1000}});
}

QJsonArray row(const d::FilePlacement &file)
{
    return {QFile::decodeName(file.relativePath.c_str()), handle(file.handle), signature(file.signature),
        file.present, file.pending};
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
            operation == "init" ? d::DomainOpen::InitializePair : d::DomainOpen::ExistingPair, std::move(reply));
    }));
    if (operation == "open" || operation == "init") return 0;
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
